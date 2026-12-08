// Star Fox Guard VR: static 3D surroundings behind the panels (VR level 2).
//
// Two optional slots, each a `.sfgscene` v1 file (little-endian: "SFGS", u32 version=1, u32 nTex, u32 nMesh;
// nTex x {u32 w, u32 h, u32 fmt (0 = RGBA8 sRGB), w*h*4 bytes, top row first}; nMesh x {u32 texIndex (0xFFFFFFFF
// none), u32 nVert, u32 nIdx, nVert x {f32 pos[3], f32 uv[2], f32 normal[3]}, nIdx x u32 (triangle list)}):
//   SFG_VR_SKY=<path>      drawn first, centred on the head (eye translation removed: both eyes see it from the same
//                          point), depth test and write off, depth forced to the far plane (gl_Position.xyww), so its
//                          size never clips. Game units, Y up, turned with the recentre like the panels.
//                          SFG_VR_SKY_SCALE=<f> scales it about the head (default 1; at maximum depth, so the scale
//                          only matters for how a sky that is smaller than the stage's reach is cut: use it to make
//                          the sky's meshes lie within the float range, nothing else).
//   SFG_VR_STAGE=<path|cube>  a model in the room: SFG_VR_STAGE_SCALE=<metres per game unit> (default 0.1),
//                          SFG_VR_STAGE_POS=x,y,z,yawDeg (metres from the recentre point, x right, y up, z back, like the
//                          panels; default 0,-1.2,0,0); it turns and moves with the recentre. "cube": a built-in 1 m checker
//                          cube (metres; the scale is ignored) standing 1.2 m right and 1.2 m ahead of the stage origin on
//                          the stage's floor plane, to test the host before the converter's files exist.
//   SFG_VR_SCENE_FLIPV=1   flip the textures' v (if the converter's uv has v up), SFG_VR_SCENE_ALPHA=<f> alpha cut-off
//                          (default 0.5; 0 turns it off), SFG_VR_SCENE_RES=<f> eye image size relative to the headset's
//                          recommended size (default 1, 0.25..2).
// Both faces of every triangle are drawn (no culling). Shading: texture x (ambient 0.45 + 0.55 x a half-Lambert term of
// a fixed directional light, from the normal in the model's own axes); texels with alpha below the cut-off are dropped.
//
// How it reaches the headset: the VR frame loop (sfg_xr_host.cpp) calls frame() once per headset frame; this file
// locates the views, draws both eyes into its own per-eye OpenXR swapchains (sRGB colour; a depth image of its own)
// with its own command pool, submits on the renderer's queue under the renderer's queue lock, and returns an
// XrCompositionLayerProjection which the host submits first, before the panel quads. Drawing at headset rate in the
// frame loop (not in the game's present) means the poses are exactly the ones submitted and the surroundings keep
// moving with the head while the game stalls (loading). The GPU objects are created, and the textures uploaded once
// (staging buffer, mip chain by vkCmdBlitImage), at the first frame, and freed in shutdown().
//
// Vulkan: render passes (not dynamic rendering), the renderer's loaded entry points (gfxvk::), Vulkan 1.0 features.
// SPIR-V: built from the GLSL below with `glslc --target-env=vulkan1.0 -O -mfmt=c` (Vulkan SDK 1.4.363.1).
#include "runtime.h"

#ifdef CT_OPENXR
#include "gfx/vulkan/backend.h"
#include "sfg_xr_scene.h"
#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace gfxvk { std::mutex& graphics_queue_mutex(); }  // the renderer's queue lock (pod_commands.cpp)

using namespace gfxvk;

namespace sfgscene {
namespace {

// ---- GLSL (scene.vert / scene.frag) ------------------------------------------------------------------------------
//
// scene.vert
//   #version 450
//   layout(location = 0) in vec3 inPos;
//   layout(location = 1) in vec2 inUv;
//   layout(location = 2) in vec3 inNormal;
//   // misc.x: 1 = sky (depth at the far plane, no lighting), misc.y: ambient, misc.z: 1 = flip v, misc.w: alpha cut-off
//   layout(push_constant) uniform PC { mat4 mvp; vec4 misc; } pc;
//   layout(location = 0) out vec2 vUv;
//   layout(location = 1) out float vLight;
//   void main() {
//       vec4 p = pc.mvp * vec4(inPos, 1.0);
//       bool sky = pc.misc.x > 0.5;
//       gl_Position = sky ? p.xyww : p;
//       vUv = vec2(inUv.x, pc.misc.z > 0.5 ? 1.0 - inUv.y : inUv.y);
//       float len = length(inNormal);
//       vec3 n = len > 1e-4 ? inNormal / len : vec3(0.0, 1.0, 0.0);
//       float d = clamp(0.5 + 0.5 * dot(n, normalize(vec3(0.35, 0.8, 0.45))), 0.0, 1.0);
//       vLight = sky ? 1.0 : pc.misc.y + (1.0 - pc.misc.y) * d;
//   }
// scene.frag
//   #version 450
//   layout(set = 0, binding = 0) uniform sampler2D tex;
//   layout(push_constant) uniform PC { mat4 mvp; vec4 misc; } pc;
//   layout(location = 0) in vec2 vUv;
//   layout(location = 1) in float vLight;
//   layout(location = 0) out vec4 outColor;
//   void main() {
//       vec4 c = texture(tex, vUv);
//       if (c.a < pc.misc.w) discard;
//       outColor = vec4(c.rgb * vLight, 1.0);
//   }
const uint32_t kVertSpv[] =
{0x07230203,0x00010000,0x000d000b,0x00000082,
0x00000000,0x00020011,0x00000001,0x0006000b,
0x00000001,0x4c534c47,0x6474732e,0x3035342e,
0x00000000,0x0003000e,0x00000000,0x00000001,
0x000b000f,0x00000000,0x00000004,0x6e69616d,
0x00000000,0x00000015,0x0000002c,0x0000003a,
0x0000003c,0x00000051,0x0000006f,0x00030047,
0x0000000b,0x00000002,0x00040048,0x0000000b,
0x00000000,0x00000005,0x00050048,0x0000000b,
0x00000000,0x00000007,0x00000010,0x00050048,
0x0000000b,0x00000000,0x00000023,0x00000000,
0x00050048,0x0000000b,0x00000001,0x00000023,
0x00000040,0x00040047,0x00000015,0x0000001e,
0x00000000,0x00030047,0x0000002a,0x00000002,
0x00050048,0x0000002a,0x00000000,0x0000000b,
0x00000000,0x00050048,0x0000002a,0x00000001,
0x0000000b,0x00000001,0x00050048,0x0000002a,
0x00000002,0x0000000b,0x00000003,0x00050048,
0x0000002a,0x00000003,0x0000000b,0x00000004,
0x00040047,0x0000003a,0x0000001e,0x00000000,
0x00040047,0x0000003c,0x0000001e,0x00000001,
0x00040047,0x00000051,0x0000001e,0x00000002,
0x00040047,0x0000006f,0x0000001e,0x00000001,
0x00020013,0x00000002,0x00030021,0x00000003,
0x00000002,0x00030016,0x00000006,0x00000020,
0x00040017,0x00000007,0x00000006,0x00000004,
0x00040018,0x0000000a,0x00000007,0x00000004,
0x0004001e,0x0000000b,0x0000000a,0x00000007,
0x00040020,0x0000000c,0x00000009,0x0000000b,
0x0004003b,0x0000000c,0x0000000d,0x00000009,
0x00040015,0x0000000e,0x00000020,0x00000001,
0x0004002b,0x0000000e,0x0000000f,0x00000000,
0x00040020,0x00000010,0x00000009,0x0000000a,
0x00040017,0x00000013,0x00000006,0x00000003,
0x00040020,0x00000014,0x00000001,0x00000013,
0x0004003b,0x00000014,0x00000015,0x00000001,
0x0004002b,0x00000006,0x00000017,0x3f800000,
0x00020014,0x0000001d,0x0004002b,0x0000000e,
0x00000020,0x00000001,0x00040015,0x00000021,
0x00000020,0x00000000,0x0004002b,0x00000021,
0x00000022,0x00000000,0x00040020,0x00000023,
0x00000009,0x00000006,0x0004002b,0x00000006,
0x00000026,0x3f000000,0x0004002b,0x00000021,
0x00000028,0x00000001,0x0004001c,0x00000029,
0x00000006,0x00000028,0x0006001e,0x0000002a,
0x00000007,0x00000006,0x00000029,0x00000029,
0x00040020,0x0000002b,0x00000003,0x0000002a,
0x0004003b,0x0000002b,0x0000002c,0x00000003,
0x00040020,0x00000036,0x00000003,0x00000007,
0x00040017,0x00000038,0x00000006,0x00000002,
0x00040020,0x00000039,0x00000003,0x00000038,
0x0004003b,0x00000039,0x0000003a,0x00000003,
0x00040020,0x0000003b,0x00000001,0x00000038,
0x0004003b,0x0000003b,0x0000003c,0x00000001,
0x00040020,0x0000003d,0x00000001,0x00000006,
0x0004002b,0x00000021,0x00000040,0x00000002,
0x0004003b,0x00000014,0x00000051,0x00000001,
0x0004002b,0x00000006,0x00000057,0x38d1b717,
0x0004002b,0x00000006,0x00000061,0x00000000,
0x0006002c,0x00000013,0x00000062,0x00000061,
0x00000017,0x00000061,0x0004002b,0x00000006,
0x00000066,0x3eb66bb9,0x0004002b,0x00000006,
0x00000067,0x3f507b1d,0x0004002b,0x00000006,
0x00000068,0x3eea8a81,0x0006002c,0x00000013,
0x00000069,0x00000066,0x00000067,0x00000068,
0x00040020,0x0000006e,0x00000003,0x00000006,
0x0004003b,0x0000006e,0x0000006f,0x00000003,
0x00050036,0x00000002,0x00000004,0x00000000,
0x00000003,0x000200f8,0x00000005,0x00050041,
0x00000010,0x00000011,0x0000000d,0x0000000f,
0x0004003d,0x0000000a,0x00000012,0x00000011,
0x0004003d,0x00000013,0x00000016,0x00000015,
0x00050051,0x00000006,0x00000018,0x00000016,
0x00000000,0x00050051,0x00000006,0x00000019,
0x00000016,0x00000001,0x00050051,0x00000006,
0x0000001a,0x00000016,0x00000002,0x00070050,
0x00000007,0x0000001b,0x00000018,0x00000019,
0x0000001a,0x00000017,0x00050091,0x00000007,
0x0000001c,0x00000012,0x0000001b,0x00060041,
0x00000023,0x00000024,0x0000000d,0x00000020,
0x00000022,0x0004003d,0x00000006,0x00000025,
0x00000024,0x000500ba,0x0000001d,0x00000027,
0x00000025,0x00000026,0x000300f7,0x00000030,
0x00000000,0x000400fa,0x00000027,0x0000002f,
0x00000033,0x000200f8,0x0000002f,0x0009004f,
0x00000007,0x00000032,0x0000001c,0x0000001c,
0x00000000,0x00000001,0x00000003,0x00000003,
0x000200f9,0x00000030,0x000200f8,0x00000033,
0x000200f9,0x00000030,0x000200f8,0x00000030,
0x000700f5,0x00000007,0x0000007e,0x00000032,
0x0000002f,0x0000001c,0x00000033,0x00050041,
0x00000036,0x00000037,0x0000002c,0x0000000f,
0x0003003e,0x00000037,0x0000007e,0x00050041,
0x0000003d,0x0000003e,0x0000003c,0x00000022,
0x0004003d,0x00000006,0x0000003f,0x0000003e,
0x00060041,0x00000023,0x00000041,0x0000000d,
0x00000020,0x00000040,0x0004003d,0x00000006,
0x00000042,0x00000041,0x000500ba,0x0000001d,
0x00000043,0x00000042,0x00000026,0x000300f7,
0x00000047,0x00000000,0x000400fa,0x00000043,
0x00000046,0x0000004b,0x000200f8,0x00000046,
0x00050041,0x0000003d,0x00000048,0x0000003c,
0x00000028,0x0004003d,0x00000006,0x00000049,
0x00000048,0x00050083,0x00000006,0x0000004a,
0x00000017,0x00000049,0x000200f9,0x00000047,
0x000200f8,0x0000004b,0x00050041,0x0000003d,
0x0000004c,0x0000003c,0x00000028,0x0004003d,
0x00000006,0x0000004d,0x0000004c,0x000200f9,
0x00000047,0x000200f8,0x00000047,0x000700f5,
0x00000006,0x0000007f,0x0000004a,0x00000046,
0x0000004d,0x0000004b,0x00050050,0x00000038,
0x0000004f,0x0000003f,0x0000007f,0x0003003e,
0x0000003a,0x0000004f,0x0004003d,0x00000013,
0x00000052,0x00000051,0x0006000c,0x00000006,
0x00000053,0x00000001,0x00000042,0x00000052,
0x000500ba,0x0000001d,0x00000058,0x00000053,
0x00000057,0x000300f7,0x0000005b,0x00000000,
0x000400fa,0x00000058,0x0000005a,0x00000060,
0x000200f8,0x0000005a,0x00060050,0x00000013,
0x0000005e,0x00000053,0x00000053,0x00000053,
0x00050088,0x00000013,0x0000005f,0x00000052,
0x0000005e,0x000200f9,0x0000005b,0x000200f8,
0x00000060,0x000200f9,0x0000005b,0x000200f8,
0x0000005b,0x000700f5,0x00000013,0x00000080,
0x0000005f,0x0000005a,0x00000062,0x00000060,
0x00050094,0x00000006,0x0000006a,0x00000080,
0x00000069,0x00050085,0x00000006,0x0000006b,
0x00000026,0x0000006a,0x00050081,0x00000006,
0x0000006c,0x00000026,0x0000006b,0x0008000c,
0x00000006,0x0000006d,0x00000001,0x0000002b,
0x0000006c,0x00000061,0x00000017,0x000300f7,
0x00000073,0x00000000,0x000400fa,0x00000027,
0x00000072,0x00000074,0x000200f8,0x00000072,
0x000200f9,0x00000073,0x000200f8,0x00000074,
0x00060041,0x00000023,0x00000075,0x0000000d,
0x00000020,0x00000028,0x0004003d,0x00000006,
0x00000076,0x00000075,0x00050083,0x00000006,
0x00000079,0x00000017,0x00000076,0x00050085,
0x00000006,0x0000007b,0x00000079,0x0000006d,
0x00050081,0x00000006,0x0000007c,0x00000076,
0x0000007b,0x000200f9,0x00000073,0x000200f8,
0x00000073,0x000700f5,0x00000006,0x00000081,
0x00000017,0x00000072,0x0000007c,0x00000074,
0x0003003e,0x0000006f,0x00000081,0x000100fd,
0x00010038};
const uint32_t kFragSpv[] =
{0x07230203,0x00010000,0x000d000b,0x00000035,
0x00000000,0x00020011,0x00000001,0x0006000b,
0x00000001,0x4c534c47,0x6474732e,0x3035342e,
0x00000000,0x0003000e,0x00000000,0x00000001,
0x0008000f,0x00000004,0x00000004,0x6e69616d,
0x00000000,0x00000011,0x00000028,0x0000002d,
0x00030010,0x00000004,0x00000007,0x00040047,
0x0000000d,0x00000021,0x00000000,0x00040047,
0x0000000d,0x00000022,0x00000000,0x00040047,
0x00000011,0x0000001e,0x00000000,0x00030047,
0x0000001a,0x00000002,0x00040048,0x0000001a,
0x00000000,0x00000005,0x00050048,0x0000001a,
0x00000000,0x00000007,0x00000010,0x00050048,
0x0000001a,0x00000000,0x00000023,0x00000000,
0x00050048,0x0000001a,0x00000001,0x00000023,
0x00000040,0x00040047,0x00000028,0x0000001e,
0x00000000,0x00040047,0x0000002d,0x0000001e,
0x00000001,0x00020013,0x00000002,0x00030021,
0x00000003,0x00000002,0x00030016,0x00000006,
0x00000020,0x00040017,0x00000007,0x00000006,
0x00000004,0x00090019,0x0000000a,0x00000006,
0x00000001,0x00000000,0x00000000,0x00000000,
0x00000001,0x00000000,0x0003001b,0x0000000b,
0x0000000a,0x00040020,0x0000000c,0x00000000,
0x0000000b,0x0004003b,0x0000000c,0x0000000d,
0x00000000,0x00040017,0x0000000f,0x00000006,
0x00000002,0x00040020,0x00000010,0x00000001,
0x0000000f,0x0004003b,0x00000010,0x00000011,
0x00000001,0x00040015,0x00000014,0x00000020,
0x00000000,0x0004002b,0x00000014,0x00000015,
0x00000003,0x00040018,0x00000019,0x00000007,
0x00000004,0x0004001e,0x0000001a,0x00000019,
0x00000007,0x00040020,0x0000001b,0x00000009,
0x0000001a,0x0004003b,0x0000001b,0x0000001c,
0x00000009,0x00040015,0x0000001d,0x00000020,
0x00000001,0x0004002b,0x0000001d,0x0000001e,
0x00000001,0x00040020,0x0000001f,0x00000009,
0x00000006,0x00020014,0x00000022,0x00040020,
0x00000027,0x00000003,0x00000007,0x0004003b,
0x00000027,0x00000028,0x00000003,0x00040017,
0x00000029,0x00000006,0x00000003,0x00040020,
0x0000002c,0x00000001,0x00000006,0x0004003b,
0x0000002c,0x0000002d,0x00000001,0x0004002b,
0x00000006,0x00000030,0x3f800000,0x00050036,
0x00000002,0x00000004,0x00000000,0x00000003,
0x000200f8,0x00000005,0x0004003d,0x0000000b,
0x0000000e,0x0000000d,0x0004003d,0x0000000f,
0x00000012,0x00000011,0x00050057,0x00000007,
0x00000013,0x0000000e,0x00000012,0x00050051,
0x00000006,0x00000018,0x00000013,0x00000003,
0x00060041,0x0000001f,0x00000020,0x0000001c,
0x0000001e,0x00000015,0x0004003d,0x00000006,
0x00000021,0x00000020,0x000500b8,0x00000022,
0x00000023,0x00000018,0x00000021,0x000300f7,
0x00000025,0x00000000,0x000400fa,0x00000023,
0x00000024,0x00000025,0x000200f8,0x00000024,
0x000100fc,0x000200f8,0x00000025,0x0008004f,
0x00000029,0x0000002b,0x00000013,0x00000013,
0x00000000,0x00000001,0x00000002,0x0004003d,
0x00000006,0x0000002e,0x0000002d,0x0005008e,
0x00000029,0x0000002f,0x0000002b,0x0000002e,
0x00050051,0x00000006,0x00000031,0x0000002f,
0x00000000,0x00050051,0x00000006,0x00000032,
0x0000002f,0x00000001,0x00050051,0x00000006,
0x00000033,0x0000002f,0x00000002,0x00070050,
0x00000007,0x00000034,0x00000031,0x00000032,
0x00000033,0x00000030,0x0003003e,0x00000028,
0x00000034,0x000100fd,0x00010038};

constexpr float kNear = 0.05f, kFar = 10000.0f;
constexpr int kRing = 3;               // command pools in flight
constexpr int kMaxFailures = 30;       // frames in a row: the scene is switched off
constexpr uint32_t kNoTexture = 0xFFFFFFFFu;
constexpr float kAmbient = 0.45f;

struct Vertex { float pos[3], uv[2], normal[3]; };
static_assert(sizeof(Vertex) == 32, "the .sfgscene vertex is 32 bytes");

struct MeshRange { uint32_t tex; uint32_t firstIndex, indexCount; int32_t vertexOffset; };
struct CpuTexture { uint32_t w = 0, h = 0; std::vector<uint8_t> rgba; };
struct CpuScene {
    std::vector<CpuTexture> tex;
    std::vector<MeshRange> mesh;
    std::vector<Vertex> vert;
    std::vector<uint32_t> idx;
    uint32_t fileMeshes = 0, fileTextures = 0;
    float bmin[3]{0, 0, 0}, bmax[3]{0, 0, 0};
};

struct GpuTex { VkImage image = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkDescriptorSet set = VK_NULL_HANDLE; };
struct ScBuf { VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; };

struct Slot {
    const char* name = "";
    bool sky = false;
    bool wanted = false;
    bool failed = false;       // load or upload failed: this slot is dropped
    bool uploaded = false;
    std::string path;
    float scale = 1.0f;        // stage: metres per game unit; sky: the sky's scale
    float pos[3]{0, -1.2f, 0};
    float yawDeg = 0;
    CpuScene cpu;
    std::vector<MeshRange> mesh;  // kept after the upload
    ScBuf vbuf, ibuf;
    std::vector<GpuTex> tex;
    VkDescriptorPool pool = VK_NULL_HANDLE;
};

struct Eye {
    XrSwapchain sc = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageVulkan2KHR> images;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> fbs;
    VkImage depth = VK_NULL_HANDLE;
    VkDeviceMemory depthMem = VK_NULL_HANDLE;
    VkImageView depthView = VK_NULL_HANDLE;
    uint32_t index = 0;
    bool acquired = false;
};

struct State {
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    bool on = false;            // configure() found a slot to show; cleared when the scene is switched off
    bool gpuTried = false, gpuReady = false;
    Slot slot[2];               // 0: sky, 1: stage
    float flipV = 0, alpha = 0.5f, resScale = 1.0f;
    // Vulkan
    VkFormat colourFormat = VK_FORMAT_UNDEFINED, depthFormat = VK_FORMAT_UNDEFINED;
    VkRenderPass pass = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe[2]{VK_NULL_HANDLE, VK_NULL_HANDLE};  // 0: sky (no depth test or write), 1: stage
    VkSampler sampler = VK_NULL_HANDLE;
    VkCommandPool cmdPool[kRing]{};
    VkCommandBuffer cmd[kRing]{};
    VkFence fence[kRing]{};
    bool fenceUsed[kRing]{};
    int ring = 0;
    Eye eye[2];
    uint32_t width = 0, height = 0;
    // the picture last drawn (what the layer shows)
    bool haveFrame = false;
    XrCompositionLayerProjectionView pv[2]{};
    XrCompositionLayerProjection layer{};
    int failures = 0;
    // log
    bool firstLogged = false;
    std::chrono::steady_clock::time_point lastLog = std::chrono::steady_clock::now();
    uint32_t frames = 0;
    double ms = 0, msMax = 0;
};
State S;

// ---- small helpers ------------------------------------------------------------------------------------------------

bool env_set(const char* name, std::string* out = nullptr) {
    const char* e = std::getenv(name);
    if (!e || !*e) return false;
    if (out) *out = e;
    return true;
}
float env_float(const char* name, float def, float lo, float hi) {
    const char* e = std::getenv(name);
    if (!e || !*e) return def;
    char* end = nullptr;
    const double v = std::strtod(e, &end);
    if (end == e || !std::isfinite(v)) {
        LOG("[sfg vr] scene: %s=%s is not a number; using %g", name, e, def);
        return def;
    }
    return float(std::min<double>(hi, std::max<double>(lo, v)));
}
bool vk_ok(VkResult r, const char* what) {
    if (r == VK_SUCCESS) return true;
    LOG("[sfg vr] scene: %s failed (VkResult %d)", what, int(r));
    return false;
}
bool xr_ok(XrResult r, const char* what) {
    if (XR_SUCCEEDED(r)) return true;
    static int logged = 0;
    if (logged++ < 20) LOG("[sfg vr] scene: %s failed (XrResult %d)", what, int(r));
    return false;
}

// ---- matrices (column-major: m[col * 4 + row], as GLSL reads a push-constant mat4) ----------------------------------

struct M4 { float m[16]; };
M4 identity() { M4 r{}; r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1; return r; }
M4 mul(const M4& a, const M4& b) {
    M4 r{};
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a.m[k * 4 + row] * b.m[c * 4 + k];
            r.m[c * 4 + row] = s;
        }
    return r;
}
// The inverse of an eye pose (the view matrix); `keepPosition` false drops the translation (the sky).
M4 view_matrix(const XrPosef& p, bool keepPosition) {
    const double x = p.orientation.x, y = p.orientation.y, z = p.orientation.z, w = p.orientation.w;
    const double n = std::sqrt(x * x + y * y + z * z + w * w);
    const double qx = n > 1e-9 ? x / n : 0, qy = n > 1e-9 ? y / n : 0, qz = n > 1e-9 ? z / n : 0, qw = n > 1e-9 ? w / n : 1;
    const double R3[3][3] = {{1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qz * qw), 2 * (qx * qz + qy * qw)},
                             {2 * (qx * qy + qz * qw), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qx * qw)},
                             {2 * (qx * qz - qy * qw), 2 * (qy * qz + qx * qw), 1 - 2 * (qx * qx + qy * qy)}};
    const double t[3] = {p.position.x, p.position.y, p.position.z};
    M4 v = identity();
    for (int c = 0; c < 3; ++c)
        for (int r = 0; r < 3; ++r) v.m[c * 4 + r] = float(R3[c][r]);  // the transpose
    for (int r = 0; r < 3; ++r)
        v.m[12 + r] = keepPosition ? float(-(R3[0][r] * t[0] + R3[1][r] * t[1] + R3[2][r] * t[2])) : 0.0f;
    return v;
}
// Perspective projection from an XrFovf, Vulkan clip space (y down, z 0..1), finite far plane.
M4 projection(const XrFovf& fov, float nearZ, float farZ) {
    const float l = std::tan(fov.angleLeft), r = std::tan(fov.angleRight), u = std::tan(fov.angleUp), d = std::tan(fov.angleDown);
    const float w = r - l, h = d - u;  // h is negative: y points down on the screen
    M4 m{};
    m.m[0] = 2 / w;
    m.m[8] = (r + l) / w;
    m.m[5] = 2 / h;
    m.m[9] = (u + d) / h;
    m.m[10] = -farZ / (farZ - nearZ);
    m.m[14] = -(farZ * nearZ) / (farZ - nearZ);
    m.m[11] = -1;
    return m;
}
// translate(p) * rotateY(theta) * scale(s), theta given as sin/cos (rotation about up, as the panels turn)
M4 model_matrix(const double p[3], double sinT, double cosT, float s) {
    M4 m = identity();
    m.m[0] = float(cosT) * s;  m.m[2] = float(-sinT) * s;
    m.m[5] = s;
    m.m[8] = float(sinT) * s;  m.m[10] = float(cosT) * s;
    m.m[12] = float(p[0]); m.m[13] = float(p[1]); m.m[14] = float(p[2]);
    return m;
}

// ---- loading ------------------------------------------------------------------------------------------------------

struct Reader {
    const uint8_t* p; size_t n, at = 0;
    bool u32(uint32_t* v) { if (n - at < 4) return false; std::memcpy(v, p + at, 4); at += 4; return true; }
    bool bytes(void* dst, size_t count) { if (n - at < count) return false; std::memcpy(dst, p + at, count); at += count; return true; }
};

void add_white(CpuScene& c, uint32_t* index) {
    if (*index != kNoTexture) return;
    CpuTexture t;
    t.w = t.h = 1;
    t.rgba = {255, 255, 255, 255};
    *index = uint32_t(c.tex.size());
    c.tex.push_back(std::move(t));
}

bool load_file(const std::string& path, CpuScene& c, std::string& err, uint32_t maxDim) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { err = "cannot open the file"; return false; }
    std::vector<uint8_t> data;
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (size < 16) { std::fclose(f); err = "the file is too short"; return false; }
    data.resize(size_t(size));
    const bool read = std::fread(data.data(), 1, data.size(), f) == data.size();
    std::fclose(f);
    if (!read) { err = "read error"; return false; }
    Reader r{data.data(), data.size()};
    uint32_t magic = 0, version = 0, nTex = 0, nMesh = 0;
    if (!r.u32(&magic) || !r.u32(&version) || !r.u32(&nTex) || !r.u32(&nMesh)) { err = "short header"; return false; }
    if (magic != 0x53474653u) { err = "not an SFGS file (bad magic)"; return false; }  // "SFGS" read little-endian
    if (version != 1) { err = "unsupported version " + std::to_string(version); return false; }
    if (nTex > 100000 || nMesh > 4000000) { err = "implausible texture or mesh count"; return false; }
    c.fileTextures = nTex;
    c.fileMeshes = nMesh;
    c.tex.reserve(nTex + 1);
    for (uint32_t i = 0; i < nTex; ++i) {
        uint32_t w, h, fmt;
        if (!r.u32(&w) || !r.u32(&h) || !r.u32(&fmt)) { err = "short texture header " + std::to_string(i); return false; }
        if (fmt != 0) { err = "texture " + std::to_string(i) + ": unsupported format " + std::to_string(fmt); return false; }
        if (!w || !h || w > maxDim || h > maxDim) { err = "texture " + std::to_string(i) + ": bad size " + std::to_string(w) + "x" + std::to_string(h); return false; }
        const size_t bytes = size_t(w) * h * 4;
        if (r.n - r.at < bytes) { err = "texture " + std::to_string(i) + ": the file ends inside its pixels"; return false; }
        CpuTexture t;
        t.w = w; t.h = h;
        t.rgba.resize(bytes);
        r.bytes(t.rgba.data(), bytes);
        c.tex.push_back(std::move(t));
    }
    uint32_t white = kNoTexture;
    bool haveBox = false;
    c.mesh.reserve(nMesh);
    for (uint32_t m = 0; m < nMesh; ++m) {
        uint32_t texIndex, nVert, nIdx;
        if (!r.u32(&texIndex) || !r.u32(&nVert) || !r.u32(&nIdx)) { err = "short mesh header " + std::to_string(m); return false; }
        if (texIndex != kNoTexture && texIndex >= nTex) { err = "mesh " + std::to_string(m) + ": texture index out of range"; return false; }
        const size_t vb = size_t(nVert) * sizeof(Vertex), ib = size_t(nIdx) * 4;
        if (r.n - r.at < vb || r.n - r.at - vb < ib) { err = "mesh " + std::to_string(m) + ": the file ends inside its data"; return false; }
        if (uint64_t(c.vert.size()) + nVert > 0x7FFFFFFFull || uint64_t(c.idx.size()) + nIdx > 0x7FFFFFFFull) { err = "too much geometry"; return false; }
        const size_t v0 = c.vert.size(), i0 = c.idx.size();
        c.vert.resize(v0 + nVert);
        r.bytes(c.vert.data() + v0, vb);
        c.idx.resize(i0 + nIdx);
        r.bytes(c.idx.data() + i0, ib);
        const uint32_t useful = nIdx - nIdx % 3;
        for (uint32_t k = 0; k < useful; ++k)
            if (c.idx[i0 + k] >= nVert) { err = "mesh " + std::to_string(m) + ": an index is out of range"; return false; }
        for (uint32_t k = 0; k < nVert; ++k) {
            const Vertex& v = c.vert[v0 + k];
            for (int a = 0; a < 3; ++a) {
                if (!std::isfinite(v.pos[a])) continue;
                if (!haveBox) c.bmin[a] = c.bmax[a] = v.pos[a];
                else { c.bmin[a] = std::min(c.bmin[a], v.pos[a]); c.bmax[a] = std::max(c.bmax[a], v.pos[a]); }
            }
            haveBox = true;
        }
        c.idx.resize(i0 + useful);
        if (!useful) { c.vert.resize(v0); continue; }  // nothing to draw
        uint32_t tex = texIndex;
        if (tex == kNoTexture) { add_white(c, &white); tex = white; }
        c.mesh.push_back({tex, uint32_t(i0), useful, int32_t(v0)});
    }
    if (c.mesh.empty()) { err = "no triangles in the file"; return false; }
    return true;
}

// A 1 m checker cube (metres) standing 1.2 m right and 1.2 m ahead of the stage origin, resting on its floor plane.
void make_cube(CpuScene& c) {
    CpuTexture t;
    t.w = t.h = 64;
    t.rgba.resize(64 * 64 * 4);
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const bool a = ((x / 8) + (y / 8)) & 1;
            uint8_t* p = &t.rgba[(y * 64 + x) * 4];
            p[0] = a ? 235 : 30; p[1] = a ? 235 : 90; p[2] = a ? 235 : 210; p[3] = 255;
        }
    c.tex.push_back(std::move(t));
    struct Face { float n[3], u[3], v[3]; };
    const Face faces[6] = {{{1, 0, 0}, {0, 0, -1}, {0, 1, 0}}, {{-1, 0, 0}, {0, 0, 1}, {0, 1, 0}},
                           {{0, 1, 0}, {1, 0, 0}, {0, 0, -1}}, {{0, -1, 0}, {1, 0, 0}, {0, 0, 1}},
                           {{0, 0, 1}, {1, 0, 0}, {0, 1, 0}}, {{0, 0, -1}, {-1, 0, 0}, {0, 1, 0}}};
    const float centre[3] = {1.2f, 0.5f, -1.2f};
    const float cu[4] = {0, 1, 1, 0}, cv[4] = {0, 0, 1, 1};
    const uint32_t order[6] = {0, 1, 2, 0, 2, 3};
    for (const Face& f : faces) {
        const uint32_t base = uint32_t(c.vert.size());
        for (int k = 0; k < 4; ++k) {
            Vertex v{};
            for (int a = 0; a < 3; ++a)
                v.pos[a] = centre[a] + 0.5f * f.n[a] + (cu[k] - 0.5f) * f.u[a] + (cv[k] - 0.5f) * f.v[a];
            v.uv[0] = cu[k]; v.uv[1] = cv[k];
            for (int a = 0; a < 3; ++a) v.normal[a] = f.n[a];
            c.vert.push_back(v);
        }
        for (uint32_t i : order) c.idx.push_back(base + i);
    }
    c.mesh.push_back({0, 0, uint32_t(c.idx.size()), 0});
    c.fileMeshes = 1;
    c.fileTextures = 1;
    for (int a = 0; a < 3; ++a) { c.bmin[a] = centre[a] - 0.5f; c.bmax[a] = centre[a] + 0.5f; }
}

void parse_stage_pos(Slot& s) {
    const char* e = std::getenv("SFG_VR_STAGE_POS");
    if (!e || !*e) return;
    float v[4] = {s.pos[0], s.pos[1], s.pos[2], s.yawDeg};
    const int n = std::sscanf(e, "%f,%f,%f,%f", &v[0], &v[1], &v[2], &v[3]);
    if (n < 3) { LOG("[sfg vr] scene: SFG_VR_STAGE_POS=%s needs x,y,z[,yawDeg]; using the default", e); return; }
    for (int i = 0; i < 4; ++i)
        if (!std::isfinite(v[i])) { LOG("[sfg vr] scene: SFG_VR_STAGE_POS=%s is not finite; using the default", e); return; }
    s.pos[0] = v[0]; s.pos[1] = v[1]; s.pos[2] = v[2];
    if (n >= 4) s.yawDeg = v[3];
}

void load_slot(Slot& s, const char* name, bool sky, const char* env, uint32_t maxDim) {
    s.name = name;
    s.sky = sky;
    std::string path;
    if (!env_set(env, &path)) return;
    s.wanted = true;
    s.path = path;
    std::string err;
    if (!sky && path == "cube") {
        make_cube(s.cpu);
        s.scale = 1.0f;
    } else {
        if (!load_file(path, s.cpu, err, maxDim)) {
            LOG("[sfg vr] scene: %s %s: %s; this slot is off", name, path.c_str(), err.c_str());
            s.failed = true;
            s.cpu = CpuScene{};
            return;
        }
        s.scale = sky ? env_float("SFG_VR_SKY_SCALE", 1.0f, 1e-6f, 1e9f) : env_float("SFG_VR_STAGE_SCALE", 0.1f, 1e-6f, 1e6f);
    }
    if (!sky) parse_stage_pos(s);
    LOG("[sfg vr] scene: %s %s %u meshes %u textures bbox (%.3f, %.3f, %.3f)-(%.3f, %.3f, %.3f) game units", name, path.c_str(),
        s.cpu.fileMeshes, s.cpu.fileTextures, s.cpu.bmin[0], s.cpu.bmin[1], s.cpu.bmin[2], s.cpu.bmax[0], s.cpu.bmax[1], s.cpu.bmax[2]);
    if (sky) LOG("[sfg vr] scene: sky scale %g, centred on the head, drawn at maximum depth", s.scale);
    else LOG("[sfg vr] scene: stage scale %g m per unit, origin at (%.2f, %.2f, %.2f) m from the recentre point, yaw %.1f degrees",
             s.scale, s.pos[0], s.pos[1], s.pos[2], s.yawDeg);
}

// ---- Vulkan objects -------------------------------------------------------------------------------------------------

uint32_t find_memory(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(R.physicalDevice, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}
bool make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props, ScBuf& out) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (!vk_ok(vkCreateBuffer(R.device, &bi, nullptr, &out.buf), "vkCreateBuffer")) { out.buf = VK_NULL_HANDLE; return false; }
    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(R.device, out.buf, &mr);
    uint32_t type = find_memory(mr.memoryTypeBits, props);
    if (type == UINT32_MAX) type = find_memory(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || !vk_ok(vkAllocateMemory(R.device, &ai, nullptr, &out.mem), "vkAllocateMemory(buffer)") ||
        !vk_ok(vkBindBufferMemory(R.device, out.buf, out.mem, 0), "vkBindBufferMemory")) {
        if (out.mem) vkFreeMemory(R.device, out.mem, nullptr);
        vkDestroyBuffer(R.device, out.buf, nullptr);
        out = {};
        return false;
    }
    return true;
}
void free_buffer(ScBuf& b) {
    if (b.buf) vkDestroyBuffer(R.device, b.buf, nullptr);
    if (b.mem) vkFreeMemory(R.device, b.mem, nullptr);
    b = {};
}
bool make_image(uint32_t w, uint32_t h, uint32_t mips, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect,
                VkImage& image, VkDeviceMemory& mem, VkImageView& view) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {w, h, 1};
    ci.mipLevels = mips;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!vk_ok(vkCreateImage(R.device, &ci, nullptr, &image), "vkCreateImage")) { image = VK_NULL_HANDLE; return false; }
    VkMemoryRequirements mr{};
    vkGetImageMemoryRequirements(R.device, image, &mr);
    uint32_t type = find_memory(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == UINT32_MAX) type = find_memory(mr.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || !vk_ok(vkAllocateMemory(R.device, &ai, nullptr, &mem), "vkAllocateMemory(image)") ||
        !vk_ok(vkBindImageMemory(R.device, image, mem, 0), "vkBindImageMemory")) {
        if (mem) vkFreeMemory(R.device, mem, nullptr);
        vkDestroyImage(R.device, image, nullptr);
        image = VK_NULL_HANDLE; mem = VK_NULL_HANDLE;
        return false;
    }
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange = {aspect, 0, mips, 0, 1};
    if (!vk_ok(vkCreateImageView(R.device, &vi, nullptr, &view), "vkCreateImageView")) {
        view = VK_NULL_HANDLE;
        vkFreeMemory(R.device, mem, nullptr);
        vkDestroyImage(R.device, image, nullptr);
        image = VK_NULL_HANDLE; mem = VK_NULL_HANDLE;
        return false;
    }
    return true;
}
void layout_barrier(VkCommandBuffer cmd, VkImage image, uint32_t baseMip, uint32_t mips, VkImageLayout from, VkImageLayout to,
                    VkAccessFlags srcAccess, VkAccessFlags dstAccess, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, baseMip, mips, 0, 1};
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}
void free_tex(GpuTex& t) {
    if (t.view) vkDestroyImageView(R.device, t.view, nullptr);
    if (t.image) vkDestroyImage(R.device, t.image, nullptr);
    if (t.mem) vkFreeMemory(R.device, t.mem, nullptr);
    t = {};
}
void free_slot_gpu(Slot& s) {
    for (GpuTex& t : s.tex) free_tex(t);
    s.tex.clear();
    if (s.pool) vkDestroyDescriptorPool(R.device, s.pool, nullptr);  // frees its sets
    s.pool = VK_NULL_HANDLE;
    free_buffer(s.vbuf);
    free_buffer(s.ibuf);
    s.uploaded = false;
}

uint32_t mip_count(uint32_t w, uint32_t h) {
    uint32_t n = 1;
    for (uint32_t m = std::max(w, h); m > 1; m >>= 1) ++n;
    return n;
}

// One slot's textures and geometry onto the GPU: a staging buffer, one submit, wait (frame loop thread, once).
bool upload_slot(Slot& s) {
    CpuScene& c = s.cpu;
    const VkFormat fmt = VK_FORMAT_R8G8B8A8_SRGB;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(R.physicalDevice, fmt, &fp);
    const VkFormatFeatureFlags blitNeeds = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                           VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    const bool canMip = (fp.optimalTilingFeatures & blitNeeds) == blitNeeds;
    size_t total = 0;
    std::vector<size_t> texOff(c.tex.size());
    for (size_t i = 0; i < c.tex.size(); ++i) { texOff[i] = total; total += c.tex[i].rgba.size(); }
    const size_t vOff = total, vBytes = c.vert.size() * sizeof(Vertex);
    total += vBytes;
    const size_t iOff = total, iBytes = c.idx.size() * 4;
    total += iBytes;

    ScBuf staging;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool good = false;
    do {
        if (!make_buffer(total, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, staging)) break;
        void* map = nullptr;
        if (!vk_ok(vkMapMemory(R.device, staging.mem, 0, VK_WHOLE_SIZE, 0, &map), "vkMapMemory(staging)")) break;
        for (size_t i = 0; i < c.tex.size(); ++i) std::memcpy(static_cast<uint8_t*>(map) + texOff[i], c.tex[i].rgba.data(), c.tex[i].rgba.size());
        std::memcpy(static_cast<uint8_t*>(map) + vOff, c.vert.data(), vBytes);
        std::memcpy(static_cast<uint8_t*>(map) + iOff, c.idx.data(), iBytes);
        vkUnmapMemory(R.device, staging.mem);
        if (!make_buffer(vBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s.vbuf)) break;
        if (!make_buffer(iBytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, s.ibuf)) break;
        s.tex.assign(c.tex.size(), GpuTex{});
        bool images = true;
        std::vector<uint32_t> mips(c.tex.size());
        for (size_t i = 0; i < c.tex.size() && images; ++i) {
            mips[i] = canMip ? mip_count(c.tex[i].w, c.tex[i].h) : 1;
            GpuTex& t = s.tex[i];
            images = make_image(c.tex[i].w, c.tex[i].h, mips[i], fmt,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT, t.image, t.mem, t.view);
        }
        if (!images) break;
        // descriptors: one combined image sampler per texture
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, uint32_t(c.tex.size())};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = uint32_t(c.tex.size());
        dpi.poolSizeCount = 1;
        dpi.pPoolSizes = &ps;
        if (!vk_ok(vkCreateDescriptorPool(R.device, &dpi, nullptr, &s.pool), "vkCreateDescriptorPool")) { s.pool = VK_NULL_HANDLE; break; }
        std::vector<VkDescriptorSetLayout> layouts(c.tex.size(), S.setLayout);
        std::vector<VkDescriptorSet> sets(c.tex.size());
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = s.pool;
        dai.descriptorSetCount = uint32_t(c.tex.size());
        dai.pSetLayouts = layouts.data();
        if (!vk_ok(vkAllocateDescriptorSets(R.device, &dai, sets.data()), "vkAllocateDescriptorSets")) break;
        std::vector<VkDescriptorImageInfo> infos(c.tex.size());
        std::vector<VkWriteDescriptorSet> writes(c.tex.size());
        for (size_t i = 0; i < c.tex.size(); ++i) {
            s.tex[i].set = sets[i];
            infos[i] = {S.sampler, s.tex[i].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstSet = sets[i];
            writes[i].dstBinding = 0;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &infos[i];
        }
        vkUpdateDescriptorSets(R.device, uint32_t(writes.size()), writes.data(), 0, nullptr);
        // the copy commands
        VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpi.queueFamilyIndex = R.queueFamily;
        if (!vk_ok(vkCreateCommandPool(R.device, &cpi, nullptr, &pool), "vkCreateCommandPool(upload)")) { pool = VK_NULL_HANDLE; break; }
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        if (!vk_ok(vkAllocateCommandBuffers(R.device, &cai, &cmd), "vkAllocateCommandBuffers(upload)")) break;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (!vk_ok(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer(upload)")) break;
        VkBufferCopy bc{vOff, 0, vBytes};
        vkCmdCopyBuffer(cmd, staging.buf, s.vbuf.buf, 1, &bc);
        bc = {iOff, 0, iBytes};
        vkCmdCopyBuffer(cmd, staging.buf, s.ibuf.buf, 1, &bc);
        for (size_t i = 0; i < c.tex.size(); ++i) {
            const CpuTexture& ct = c.tex[i];
            const VkImage img = s.tex[i].image;
            const uint32_t n = mips[i];
            layout_barrier(cmd, img, 0, n, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.bufferOffset = texOff[i];
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {ct.w, ct.h, 1};
            vkCmdCopyBufferToImage(cmd, staging.buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            int32_t sw = int32_t(ct.w), sh = int32_t(ct.h);
            for (uint32_t m = 1; m < n; ++m) {
                layout_barrier(cmd, img, m - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                const int32_t dw = std::max(1, sw / 2), dh = std::max(1, sh / 2);
                VkImageBlit blit{};
                blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m - 1, 0, 1};
                blit.srcOffsets[1] = {sw, sh, 1};
                blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1};
                blit.dstOffsets[1] = {dw, dh, 1};
                vkCmdBlitImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
                sw = dw; sh = dh;
            }
            if (n > 1)
                layout_barrier(cmd, img, 0, n - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
            layout_barrier(cmd, img, n - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        }
        if (!vk_ok(vkEndCommandBuffer(cmd), "vkEndCommandBuffer(upload)")) break;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (!vk_ok(vkCreateFence(R.device, &fi, nullptr, &fence), "vkCreateFence(upload)")) { fence = VK_NULL_HANDLE; break; }
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        VkResult sr;
        {
            std::lock_guard<std::mutex> queue(graphics_queue_mutex());
            sr = vkQueueSubmit(R.queue, 1, &si, fence);
        }
        if (!vk_ok(sr, "vkQueueSubmit(upload)")) break;
        if (!vk_ok(vkWaitForFences(R.device, 1, &fence, VK_TRUE, 30ull * 1000000000ull), "vkWaitForFences(upload)")) {
            // the GPU may still read the staging buffer: leak it rather than free it under the copy
            staging = {};
            pool = VK_NULL_HANDLE;
            fence = VK_NULL_HANDLE;
            break;
        }
        good = true;
    } while (false);
    if (fence) vkDestroyFence(R.device, fence, nullptr);
    if (pool) vkDestroyCommandPool(R.device, pool, nullptr);
    free_buffer(staging);
    if (!good) { free_slot_gpu(s); return false; }
    s.mesh = c.mesh;
    c.tex.clear(); c.tex.shrink_to_fit();
    c.vert.clear(); c.vert.shrink_to_fit();
    c.idx.clear(); c.idx.shrink_to_fit();
    s.uploaded = true;
    return true;
}

void destroy_eye(Eye& e) {
    for (VkFramebuffer f : e.fbs) vkDestroyFramebuffer(R.device, f, nullptr);
    for (VkImageView v : e.views) vkDestroyImageView(R.device, v, nullptr);
    e.fbs.clear();
    e.views.clear();
    if (e.depthView) vkDestroyImageView(R.device, e.depthView, nullptr);
    if (e.depth) vkDestroyImage(R.device, e.depth, nullptr);
    if (e.depthMem) vkFreeMemory(R.device, e.depthMem, nullptr);
    e.depthView = VK_NULL_HANDLE; e.depth = VK_NULL_HANDLE; e.depthMem = VK_NULL_HANDLE;
    if (e.sc) xrDestroySwapchain(e.sc);
    e.sc = XR_NULL_HANDLE;
    e.images.clear();
    e.acquired = false;
}

void destroy_gpu() {
    if (!R.device) return;
    for (Eye& e : S.eye) destroy_eye(e);
    for (Slot& s : S.slot) free_slot_gpu(s);
    for (int i = 0; i < kRing; ++i) {
        if (S.fence[i]) vkDestroyFence(R.device, S.fence[i], nullptr);
        if (S.cmdPool[i]) vkDestroyCommandPool(R.device, S.cmdPool[i], nullptr);  // frees its buffer
        S.fence[i] = VK_NULL_HANDLE; S.cmdPool[i] = VK_NULL_HANDLE; S.cmd[i] = VK_NULL_HANDLE; S.fenceUsed[i] = false;
    }
    for (VkPipeline& p : S.pipe) { if (p) vkDestroyPipeline(R.device, p, nullptr); p = VK_NULL_HANDLE; }
    if (S.layout) vkDestroyPipelineLayout(R.device, S.layout, nullptr);
    if (S.setLayout) vkDestroyDescriptorSetLayout(R.device, S.setLayout, nullptr);
    if (S.sampler) vkDestroySampler(R.device, S.sampler, nullptr);
    if (S.vs) vkDestroyShaderModule(R.device, S.vs, nullptr);
    if (S.fs) vkDestroyShaderModule(R.device, S.fs, nullptr);
    if (S.pass) vkDestroyRenderPass(R.device, S.pass, nullptr);
    S.layout = VK_NULL_HANDLE; S.setLayout = VK_NULL_HANDLE; S.sampler = VK_NULL_HANDLE;
    S.vs = VK_NULL_HANDLE; S.fs = VK_NULL_HANDLE; S.pass = VK_NULL_HANDLE;
    S.gpuReady = false;
    S.haveFrame = false;
}

bool make_pipelines() {
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = sizeof kVertSpv;
    mi.pCode = kVertSpv;
    if (!vk_ok(vkCreateShaderModule(R.device, &mi, nullptr, &S.vs), "vkCreateShaderModule(vert)")) { S.vs = VK_NULL_HANDLE; return false; }
    mi.codeSize = sizeof kFragSpv;
    mi.pCode = kFragSpv;
    if (!vk_ok(vkCreateShaderModule(R.device, &mi, nullptr, &S.fs), "vkCreateShaderModule(frag)")) { S.fs = VK_NULL_HANDLE; return false; }
    VkDescriptorSetLayoutBinding lb{};
    lb.binding = 0;
    lb.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    lb.descriptorCount = 1;
    lb.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &lb;
    if (!vk_ok(vkCreateDescriptorSetLayout(R.device, &li, nullptr, &S.setLayout), "vkCreateDescriptorSetLayout")) { S.setLayout = VK_NULL_HANDLE; return false; }
    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 80};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &S.setLayout;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if (!vk_ok(vkCreatePipelineLayout(R.device, &pli, nullptr, &S.layout), "vkCreatePipelineLayout")) { S.layout = VK_NULL_HANDLE; return false; }
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.maxLod = VK_LOD_CLAMP_NONE;
    if (R.enabledFeatures.samplerAnisotropy) {
        sci.anisotropyEnable = VK_TRUE;
        sci.maxAnisotropy = std::min(8.0f, R.properties.limits.maxSamplerAnisotropy);
    }
    if (!vk_ok(vkCreateSampler(R.device, &sci, nullptr, &S.sampler), "vkCreateSampler")) { S.sampler = VK_NULL_HANDLE; return false; }

    VkPipelineShaderStageCreateInfo stages[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                              {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT; stages[0].module = S.vs; stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; stages[1].module = S.fs; stages[1].pName = "main";
    VkVertexInputBindingDescription vb{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[3] = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(Vertex, pos))},
                                               {1, 0, VK_FORMAT_R32G32_SFLOAT, uint32_t(offsetof(Vertex, uv))},
                                               {2, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(Vertex, normal))}};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = 3; vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;  // both faces: the converter's winding is not relied on
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
    for (int i = 0; i < 2; ++i) {
        VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        dss.depthTestEnable = i == 1 ? VK_TRUE : VK_FALSE;   // the sky: no test, no write
        dss.depthWriteEnable = i == 1 ? VK_TRUE : VK_FALSE;
        dss.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gp.stageCount = 2; gp.pStages = stages;
        gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia; gp.pViewportState = &vp; gp.pRasterizationState = &rs;
        gp.pMultisampleState = &ms; gp.pDepthStencilState = &dss; gp.pColorBlendState = &cb; gp.pDynamicState = &ds;
        gp.layout = S.layout; gp.renderPass = S.pass; gp.subpass = 0;
        if (!vk_ok(vkCreateGraphicsPipelines(R.device, VK_NULL_HANDLE, 1, &gp, nullptr, &S.pipe[i]), "vkCreateGraphicsPipelines")) {
            S.pipe[i] = VK_NULL_HANDLE;
            return false;
        }
    }
    return true;
}

bool make_render_pass() {
    VkAttachmentDescription at[2]{};
    at[0].format = S.colourFormat;
    at[0].samples = VK_SAMPLE_COUNT_1_BIT;
    at[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    at[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    at[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;  // as the runtime hands the image over
    at[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;    // and takes it back
    at[1].format = S.depthFormat;
    at[1].samples = VK_SAMPLE_COUNT_1_BIT;
    at[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    at[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    at[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    at[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    at[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cr{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, dr{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr; sp.pDepthStencilAttachment = &dr;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    VkSubpassDependency dep[2]{};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL; dep[0].dstSubpass = 0;  // the previous use of the depth image / the runtime's image
    dep[0].srcStageMask = stage; dep[0].dstStageMask = stage;
    dep[0].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    dep[1].srcSubpass = 0; dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = stage; dep[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rp.attachmentCount = 2; rp.pAttachments = at;
    rp.subpassCount = 1; rp.pSubpasses = &sp;
    rp.dependencyCount = 2; rp.pDependencies = dep;
    if (!vk_ok(vkCreateRenderPass(R.device, &rp, nullptr, &S.pass), "vkCreateRenderPass")) { S.pass = VK_NULL_HANDLE; return false; }
    return true;
}

bool make_eye(int e, uint32_t w, uint32_t h) {
    Eye& eye = S.eye[e];
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = int64_t(S.colourFormat);
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    if (!xr_ok(xrCreateSwapchain(S.session, &ci, &eye.sc), "xrCreateSwapchain")) { eye.sc = XR_NULL_HANDLE; return false; }
    uint32_t count = 0;
    xrEnumerateSwapchainImages(eye.sc, 0, &count, nullptr);
    eye.images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
    if (!xr_ok(xrEnumerateSwapchainImages(eye.sc, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader*>(eye.images.data())),
               "xrEnumerateSwapchainImages"))
        return false;
    if (!make_image(w, h, 1, S.depthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, eye.depth, eye.depthMem, eye.depthView))
        return false;
    for (uint32_t i = 0; i < count; ++i) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = eye.images[i].image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = S.colourFormat;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        if (!vk_ok(vkCreateImageView(R.device, &vi, nullptr, &view), "vkCreateImageView(eye)")) return false;
        eye.views.push_back(view);
        const VkImageView atts[2] = {view, eye.depthView};
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = S.pass;
        fi.attachmentCount = 2;
        fi.pAttachments = atts;
        fi.width = w; fi.height = h; fi.layers = 1;
        VkFramebuffer fb = VK_NULL_HANDLE;
        if (!vk_ok(vkCreateFramebuffer(R.device, &fi, nullptr, &fb), "vkCreateFramebuffer")) return false;
        eye.fbs.push_back(fb);
    }
    return true;
}

// Everything that does not depend on a scene file: formats, render pass, pipelines, eye swapchains, command pools.
bool init_gpu() {
    S.gpuTried = true;
    if (!R.device || !R.queue) { LOG("[sfg vr] scene: the renderer's Vulkan device is not up; scene off"); return false; }
    uint32_t n = 0;
    xrEnumerateSwapchainFormats(S.session, 0, &n, nullptr);
    std::vector<int64_t> formats(n);
    if (!n || !xr_ok(xrEnumerateSwapchainFormats(S.session, n, &n, formats.data()), "xrEnumerateSwapchainFormats")) return false;
    for (VkFormat want : {VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_SRGB})
        for (int64_t f : formats)
            if (S.colourFormat == VK_FORMAT_UNDEFINED && f == int64_t(want)) S.colourFormat = want;
    if (S.colourFormat == VK_FORMAT_UNDEFINED) { LOG("[sfg vr] scene: the headset offers no 8-bit sRGB image format; scene off"); return false; }
    for (VkFormat want : {VK_FORMAT_D32_SFLOAT, VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D16_UNORM}) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(R.physicalDevice, want, &fp);
        if (S.depthFormat == VK_FORMAT_UNDEFINED && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) S.depthFormat = want;
    }
    if (S.depthFormat == VK_FORMAT_UNDEFINED) { LOG("[sfg vr] scene: no usable depth format; scene off"); return false; }
    XrViewConfigurationView views[2]{{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t vn = 0;
    if (!xr_ok(xrEnumerateViewConfigurationViews(S.instance, S.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &vn, views),
               "xrEnumerateViewConfigurationViews") || vn != 2)
        return false;
    const uint32_t maxDim = R.properties.limits.maxImageDimension2D;
    S.width = std::min<uint32_t>(maxDim, std::max<uint32_t>(64, uint32_t(views[0].recommendedImageRectWidth * S.resScale)));
    S.height = std::min<uint32_t>(maxDim, std::max<uint32_t>(64, uint32_t(views[0].recommendedImageRectHeight * S.resScale)));
    if (!make_render_pass() || !make_pipelines()) return false;
    for (int e = 0; e < 2; ++e)
        if (!make_eye(e, S.width, S.height)) return false;
    for (int i = 0; i < kRing; ++i) {
        VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpi.queueFamilyIndex = R.queueFamily;
        if (!vk_ok(vkCreateCommandPool(R.device, &cpi, nullptr, &S.cmdPool[i]), "vkCreateCommandPool")) { S.cmdPool[i] = VK_NULL_HANDLE; return false; }
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = S.cmdPool[i];
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        if (!vk_ok(vkAllocateCommandBuffers(R.device, &cai, &S.cmd[i]), "vkAllocateCommandBuffers")) return false;
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (!vk_ok(vkCreateFence(R.device, &fi, nullptr, &S.fence[i]), "vkCreateFence")) { S.fence[i] = VK_NULL_HANDLE; return false; }
    }
    S.gpuReady = true;
    LOG("[sfg vr] scene: eye images %ux%u (recommended %ux%u x %.2f), colour format %d, depth format %d, %zu+%zu swapchain images",
        S.width, S.height, views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight, S.resScale, int(S.colourFormat),
        int(S.depthFormat), S.eye[0].images.size(), S.eye[1].images.size());
    return true;
}

struct PushConstants { float mvp[16]; float misc[4]; };
static_assert(sizeof(PushConstants) == 80, "push constant block");

void draw_slot(VkCommandBuffer cmd, const Slot& s, const M4& projView, const Ref& ref) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, S.pipe[s.sky ? 0 : 1]);
    const VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &s.vbuf.buf, &zero);
    vkCmdBindIndexBuffer(cmd, s.ibuf.buf, 0, VK_INDEX_TYPE_UINT32);
    // projView is projection * view; the model turns with the recentre
    double yaw[2];  // sin, cos of the model's turn about up
    double position[3] = {0, 0, 0};
    if (s.sky) {
        yaw[0] = ref.sinYaw; yaw[1] = ref.cosYaw;
    } else {
        const double a = s.yawDeg * 0.017453292519943295, sa = std::sin(a), ca = std::cos(a);
        yaw[0] = ref.sinYaw * ca + ref.cosYaw * sa;
        yaw[1] = ref.cosYaw * ca - ref.sinYaw * sa;
        position[0] = ref.pos[0] + s.pos[0] * ref.cosYaw + s.pos[2] * ref.sinYaw;
        position[1] = ref.pos[1] + s.pos[1];
        position[2] = ref.pos[2] - s.pos[0] * ref.sinYaw + s.pos[2] * ref.cosYaw;
    }
    const M4 mvp = mul(projView, model_matrix(position, yaw[0], yaw[1], s.scale));
    PushConstants pc;
    std::memcpy(pc.mvp, mvp.m, sizeof pc.mvp);
    pc.misc[0] = s.sky ? 1.0f : 0.0f;
    pc.misc[1] = kAmbient;
    pc.misc[2] = S.flipV;
    pc.misc[3] = S.alpha;
    vkCmdPushConstants(cmd, S.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    uint32_t bound = UINT32_MAX;
    for (const MeshRange& m : s.mesh) {
        if (m.tex != bound) {
            bound = m.tex;
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, S.layout, 0, 1, &s.tex[m.tex].set, 0, nullptr);
        }
        vkCmdDrawIndexed(cmd, m.indexCount, 1, m.firstIndex, m.vertexOffset, 0);
    }
}

void fail_frame(const char* why) {
    if (++S.failures >= kMaxFailures) {
        LOG("[sfg vr] scene: %s, %d frames in a row; the scene is switched off", why, S.failures);
        S.on = false;
    }
}

}  // namespace

// ---- public ---------------------------------------------------------------------------------------------------------

void configure(XrInstance instance, XrSystemId system, XrSession session) {
    S.instance = instance;
    S.system = system;
    S.session = session;
    if (!env_set("SFG_VR_SKY") && !env_set("SFG_VR_STAGE")) return;  // behaviour exactly as before
    // the renderer's device exists here (configure runs from sfg_xr_vk_ready): its image size limit bounds the textures
    const uint32_t maxDim = R.device ? R.properties.limits.maxImageDimension2D : 4096;
    const char* flip = std::getenv("SFG_VR_SCENE_FLIPV");
    S.flipV = flip && flip[0] == '1' ? 1.0f : 0.0f;
    S.alpha = env_float("SFG_VR_SCENE_ALPHA", 0.5f, 0.0f, 1.0f);
    S.resScale = env_float("SFG_VR_SCENE_RES", 1.0f, 0.25f, 2.0f);
    load_slot(S.slot[0], "sky", true, "SFG_VR_SKY", maxDim);
    load_slot(S.slot[1], "stage", false, "SFG_VR_STAGE", maxDim);
    S.on = false;
    for (const Slot& s : S.slot) if (s.wanted && !s.failed) S.on = true;
    if (!S.on) LOG("[sfg vr] scene: nothing to show; the panels go out alone");
}

bool active() { return S.on; }

const XrCompositionLayerBaseHeader* frame(XrSpace base, XrTime time, const Ref& ref) {
    if (!S.on) return nullptr;
    const XrCompositionLayerBaseHeader* previous =
        S.haveFrame ? reinterpret_cast<const XrCompositionLayerBaseHeader*>(&S.layer) : nullptr;
    if (!S.gpuReady) {
        if (S.gpuTried || !init_gpu()) {
            S.on = false;
            LOG("[sfg vr] scene: could not set up the GPU objects; the scene is switched off");
            return nullptr;
        }
    }
    for (Slot& s : S.slot) {
        if (s.wanted && !s.failed && !s.uploaded) {
            if (upload_slot(s)) LOG("[sfg vr] scene: %s uploaded (%zu draws, %zu textures)", s.name, s.mesh.size(), s.tex.size());
            else { s.failed = true; LOG("[sfg vr] scene: %s %s: the upload failed; this slot is off", s.name, s.path.c_str()); }
        }
    }
    bool any = false;
    for (const Slot& s : S.slot) any = any || (s.uploaded && !s.failed);
    if (!any) { S.on = false; return nullptr; }

    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = time;
    li.space = base;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t vn = 0;
    const XrViewStateFlags need = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
    if (!xr_ok(xrLocateViews(S.session, &li, &vs, 2, &vn, views), "xrLocateViews") || vn != 2 || (vs.viewStateFlags & need) != need)
        return previous;  // no tracking this frame: the last picture, where it was

    const auto t0 = std::chrono::steady_clock::now();
    // the previous submission using this command pool must be done (before the images are acquired)
    const int slot = S.ring;
    if (S.fenceUsed[slot]) {
        if (!vk_ok(vkWaitForFences(R.device, 1, &S.fence[slot], VK_TRUE, 1000000000ull), "vkWaitForFences(frame)")) { fail_frame("the GPU did not finish"); return previous; }
        vkResetFences(R.device, 1, &S.fence[slot]);
        S.fenceUsed[slot] = false;
    }
    bool got = true;
    {
        // the runtime may use the renderer's queue in any of these calls: under the queue lock
        std::lock_guard<std::mutex> queue(graphics_queue_mutex());
        for (Eye& e : S.eye) {
            XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            if (!xr_ok(xrAcquireSwapchainImage(e.sc, &ai, &e.index), "xrAcquireSwapchainImage")) { got = false; continue; }
            e.acquired = true;
            XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wi.timeout = 50000000;  // 50 ms
            const XrResult wr = xrWaitSwapchainImage(e.sc, &wi);
            if (wr != XR_SUCCESS) { xr_ok(wr == XR_TIMEOUT_EXPIRED ? XR_ERROR_RUNTIME_FAILURE : wr, "xrWaitSwapchainImage"); got = false; }  // a timeout is a "success" code but the image is not ours yet
        }
        if (!got) {
            for (Eye& e : S.eye)
                if (e.acquired) { XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO}; xrReleaseSwapchainImage(e.sc, &ri); e.acquired = false; }
        }
    }
    if (!got) { fail_frame("the eye images were not available"); return previous; }

    vkResetCommandPool(R.device, S.cmdPool[slot], 0);
    VkCommandBuffer cmd = S.cmd[slot];
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    bool recorded = vk_ok(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
    for (int e = 0; recorded && e < 2; ++e) {
        const M4 proj = projection(views[e].fov, kNear, kFar);
        VkClearValue clear[2]{};
        clear[0].color = {{0.004f, 0.004f, 0.012f, 1.0f}};
        clear[1].depthStencil = {1.0f, 0};
        VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rb.renderPass = S.pass;
        rb.framebuffer = S.eye[e].fbs[S.eye[e].index];
        rb.renderArea = {{0, 0}, {S.width, S.height}};
        rb.clearValueCount = 2;
        rb.pClearValues = clear;
        vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        const VkViewport vp{0, 0, float(S.width), float(S.height), 0.0f, 1.0f};
        const VkRect2D sc{{0, 0}, {S.width, S.height}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        for (const Slot& s : S.slot) {  // sky first, then the stage
            if (!s.uploaded || s.failed) continue;
            // the sky: the head's turn only (both eyes at the same point: infinitely far); the stage: the eye's own pose
            draw_slot(cmd, s, mul(proj, view_matrix(views[e].pose, !s.sky)), ref);
        }
        vkCmdEndRenderPass(cmd);
    }
    if (recorded) recorded = vk_ok(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
    bool submitted = false;
    {
        std::lock_guard<std::mutex> queue(graphics_queue_mutex());
        if (recorded) {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            submitted = vk_ok(vkQueueSubmit(R.queue, 1, &si, S.fence[slot]), "vkQueueSubmit(frame)");
        }
        // the images go back whatever happened; on a failure the layer keeps showing the last good picture
        for (Eye& e : S.eye) {
            if (!e.acquired) continue;
            XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            xr_ok(xrReleaseSwapchainImage(e.sc, &ri), "xrReleaseSwapchainImage");
            e.acquired = false;
        }
    }
    if (!submitted) { fail_frame("the scene commands failed"); return previous; }
    S.fenceUsed[slot] = true;
    S.ring = (S.ring + 1) % kRing;
    S.failures = 0;
    for (int e = 0; e < 2; ++e) {
        S.pv[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        S.pv[e].pose = views[e].pose;
        S.pv[e].fov = views[e].fov;
        S.pv[e].subImage.swapchain = S.eye[e].sc;
        S.pv[e].subImage.imageRect = {{0, 0}, {int32_t(S.width), int32_t(S.height)}};
        S.pv[e].subImage.imageArrayIndex = 0;
    }
    S.layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    S.layer.layerFlags = 0;
    S.layer.space = base;
    S.layer.viewCount = 2;
    S.layer.views = S.pv;
    S.haveFrame = true;
    if (!S.firstLogged) { S.firstLogged = true; LOG("[sfg vr] scene: first frame drawn; the projection layer goes out before the panels"); }
    // the CPU time of recording and submitting, once per 5 s
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    ++S.frames;
    S.ms += ms;
    S.msMax = std::max(S.msMax, ms);
    if (t1 - S.lastLog >= std::chrono::seconds(5)) {
        LOG("[sfg vr] scene: %u frames in %.1f s, CPU record+submit %.2f ms avg, %.2f ms max (GPU time not measured)", S.frames,
            std::chrono::duration<double>(t1 - S.lastLog).count(), S.ms / std::max(1u, S.frames), S.msMax);
        S.lastLog = t1;
        S.frames = 0; S.ms = S.msMax = 0;
    }
    return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&S.layer);
}

void shutdown() {
    if (!S.gpuTried && !S.on) return;
    S.on = false;
    if (R.device) {
        std::lock_guard<std::mutex> queue(graphics_queue_mutex());
        vkDeviceWaitIdle(R.device);
        destroy_gpu();
    }
    S.gpuTried = false;
}

}  // namespace sfgscene
#endif  // CT_OPENXR
