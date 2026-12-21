// SPDX-FileCopyrightText: 2026 Aditya Mehra <aix.m@outlook.com>
// SPDX-License-Identifier: Apache-2.0
#include "xr/XrCompositor.hpp"

#include "color/Vibrance.hpp"
#include "graphics/PixelFormat.hpp"
#include "graphics/RadianceHdr.hpp"
#include "spatial/PointerFilter.hpp"
#include "spatial/Recline.hpp"
#include "spatial/Sharpness.hpp"
#include "spatial/Dock.hpp"
#include "spatial/Gamepad.hpp"
#include "spatial/LiveView.hpp"
#include "xr/ControllerRenderer.hpp"
#include "xr/RoomPackage.hpp"
#include "xr/SceneRenderer.hpp"
#include "xr/RuntimeApps.hpp"
#include "xr/ViewShot.hpp"
#include "xr/VirtualGamepad.hpp"
#include "spatial/NotificationPanel.hpp"
#include "spatial/LauncherGrid.hpp"
#include "spatial/SpatialLayout.hpp"
#include "spatial/VirtualKeyboard.hpp"
#include "spatial/WindowFrame.hpp"
#include "xr/FrameArt.hpp"
#include "xr/LayerBridge.hpp"
#include "xr/LiveRoom.hpp"
#include "xr/LiveSurround.hpp"
#include "xr/XrInput.hpp"
#include "video3d/DepthWorker.hpp"
#include "video3d/Recorder.hpp"

#include <time.h>
#include <vulkan/vulkan.h>
#define XR_USE_GRAPHICS_API_VULKAN
#define XR_USE_TIMESPEC
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <openxr/XR_MNDX_composition_layer_hdr.h>
#include <openxr/XR_MNDX_composition_layer_backdrop_blur.h>
#include <wayland-protocols/color-management-v1-enum.h>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QLinearGradient>
#include <QPainter>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QSaveFile>
#include <QStandardPaths>
#include <QStringList>
#include <QScopeGuard>
#include <QThreadPool>
#include <QTime>

#include <cstddef>
#include <unordered_map>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <QFloat16>

#include <pthread.h>
#include <algorithm>
#include <future>
#include <array>
#include <chrono>
#include <numeric>
#include <tuple>
#include <cmath>
#include <cstring>
#include <map>
#include <limits>
#include <condition_variable>
#include <deque>
#include <string>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <unordered_set>
#include <vector>

Q_LOGGING_CATEGORY(lcXr, "rifthome.xr")

namespace RiftHome::Xr
{

namespace
{

using Clock = std::chrono::steady_clock;

VkFormat vkFormatFromDrm(uint32_t fourcc)
{
    switch (fourcc) {
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XRGB8888:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_XBGR8888:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case DRM_FORMAT_P010: // its luma plane; the chroma plane (R16G16, half size) is imported beside it
        return VK_FORMAT_R16_UNORM;
    case DRM_FORMAT_NV12: // its luma plane; the chroma plane (R8G8, half size) is uploaded beside it (a camera's picture)
        return VK_FORMAT_R8_UNORM;
    case DRM_FORMAT_ABGR2101010:
    case DRM_FORMAT_XBGR2101010:
        return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case DRM_FORMAT_ARGB2101010:
    case DRM_FORMAT_XRGB2101010:
        return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case DRM_FORMAT_ABGR16161616F:
    case DRM_FORMAT_XBGR16161616F:
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}

uint32_t bytesPerPixel(VkFormat format)
{
    return format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
}

constexpr uint32_t kOpaque = 1; //!< the window pass's flags (window.comp)
constexpr uint32_t kYuvBt2020 = 4; //!< P010: luma and chroma planes, BT.2020 non-constant luminance, limited range
constexpr uint32_t kOutline = 8; //!< the window's outline: its corners rounded, its outermost pixel ring clear
constexpr uint32_t kYuvBt709 = 16; //!< NV12: luma and chroma planes, 8-bit, BT.709, limited range (a camera's picture)
constexpr uint32_t kVibrant = 32; //!< the film's colours made vibrant (Color::vibrant), in the layer's values:
constexpr uint32_t kLayerBt2020 = 64; //!< their primaries BT.2020 (else BT.709)
constexpr uint32_t kLayerPq = 128; //!< PQ-encoded
constexpr uint32_t kLayerSrgb = 256; //!< sRGB-encoded (else linear, 1.0 the reference white)
constexpr uint32_t kLayerSdr = 512; //!< SDR: kept within its white (RiftLinux shows no more)

//! How a buffer reaches its swapchain through the window pass.
struct Target {
    VkFormat source; //!< the client's buffer, sampled
    VkFormat swapchain; //!< what the runtime gets
    VkFormat storage; //!< the pass's image, copied bit for bit into the swapchain image (UNORM for an sRGB swapchain)
    bool floatOutput; //!< the rgba16f pipeline, else rgba8
    uint32_t flags;
    Color::LayerDecode decode; //!< the curve and conversions on the way
};

std::optional<Target> chooseTarget(const Color::LayerPlan &plan, uint32_t drmFormat, const std::set<int64_t> &available, bool shm = false)
{
    // NV12 and P010: a client's video (its luma and chroma planes imported apart: yuvDmabuf), or a camera's picture in
    // Rift Home's own shared memory (its chroma uploaded beside it).
    const VkFormat source = vkFormatFromDrm(drmFormat);
    if (plan.path == Color::LayerPath::Unsupported || source == VK_FORMAT_UNDEFINED) {
        return std::nullopt;
    }
    // A camera's picture is not opaque here: its colour comes with alpha 1 from the pass, and its lens pass fades its
    // edges and clears the pinhole picture's margins (shown opaque, they were black bands).
    const bool yuv = drmFormat == DRM_FORMAT_NV12 || drmFormat == DRM_FORMAT_P010;
    const uint32_t opaque = (Graphics::hasAlpha(drmFormat) || (yuv && shm) ? 0u : kOpaque)
        | (drmFormat == DRM_FORMAT_P010 ? kYuvBt2020 : 0u) | (drmFormat == DRM_FORMAT_NV12 ? kYuvBt709 : 0u);
    Target t{};
    if (plan.path == Color::LayerPath::ConvertToLinearFloat) {
        t = {source, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, true, opaque, plan.decode};
    } else if (plan.path == Color::LayerPath::ReencodeSrgb) {
        t = {source, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, false, opaque, plan.decode};
    } else {
        switch (plan.format) {
        case Color::SwapchainFormat::Srgb8:
            t = {source, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, false, opaque};
            break;
        case Color::SwapchainFormat::Unorm8:
            t = {source, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, false, opaque};
            break;
        case Color::SwapchainFormat::Unorm10: // no 10-bit swapchains in the runtime: float keeps every value
        case Color::SwapchainFormat::Float16:
            t = {source, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, true, opaque};
            break;
        }
    }
    if (!available.contains(t.swapchain)) {
        return std::nullopt;
    }
    return t;
}

/*!
 * A client's video in two planes (P010: HDR, NV12: SDR; Firefox's VA-API decoder's): its luma and its chroma (half the
 * size each way) imported as images of their own, in lumaFormat and chromaFormat, made RGB in the window pass.
 */
bool yuvDmabuf(const Target &target, const BufferHandoff &buffer)
{
    return (target.flags & (kYuvBt2020 | kYuvBt709)) != 0 && buffer.kind == BufferHandoff::Kind::Dmabuf && buffer.planes.size() >= 2;
}
VkFormat lumaFormat(uint32_t drmFormat)
{
    return drmFormat == DRM_FORMAT_P010 ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM;
}
VkFormat chromaFormat(uint32_t drmFormat)
{
    return drmFormat == DRM_FORMAT_P010 ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM;
}

//! The window pass's push constants (window.comp).
struct PassParams {
    int32_t size[2];
    int32_t offset[2];
    int32_t windowSize[2];
    float radius;
    uint32_t flags;
    uint32_t curve; //!< Color::DecodeCurve
    float exponent;
    float gain;
    uint32_t convert; //!< 1: the matrix, 2: encoded again as sRGB
    float m[12]; //!< the matrix's rows as vec4s, their w the source's luminance weights (HLG)
    float scale[2]; //!< window pixels a buffer pixel (a video surface shown at another size than its buffer's)
    float yuvMax = 1.0f; //!< P010: the largest encoded value the converted colour may reach (the content's peak in PQ)
    float vibrance = 0.0f; //!< kVibrant: how much (Color::kVibrantAmount)
    int32_t crop[2] = {0, 0}; //!< the picture's top-left in the buffer (a crop of it: wp_viewport's source)
};
static_assert(sizeof(PassParams) == 120 && offsetof(PassParams, m) == 48 && offsetof(PassParams, scale) == 96 && offsetof(PassParams, crop) == 112,
              "window.comp's push constants (std430)");

//! Where a surface sits in its window's visible geometry, for the corners.
struct SurfaceGeometry {
    int x = 0;
    int y = 0;
    int windowWidth = 0;
    int windowHeight = 0;
    int width = 0; //!< the surface itself in window pixels (a video's buffer is often shown bigger or smaller: viewporter)
    int height = 0;
    bool vibrant = false; //!< its window's film in vibrant colours (the cinema screen's colour buttons, mpv)
};

const uint32_t kWindowPassRgba8[] =
#include "window_rgba8.spv.h"
    ;
const uint32_t kWindowPassRgba16f[] =
#include "window_rgba16f.spv.h"
    ;

//! The resample pass's push constants (resample.comp): sharp windows near and far.
struct DownsampleParams {
    int32_t masterSize[2];
    int32_t shownSize[2];
    uint32_t encoding; //!< 0 linear values, 1 sRGB, 2 PQ
    uint32_t mode; //!< 0 smaller (area filter), 1 twice as big (Lanczos-2), 2 twice as big through a lens
    uint32_t edges; //!< the window's own edges (SurfaceLayer::edges): the copy's outermost pixels there clear
    float sharpen; //!< twice as big: sharpened this much (0 none; a live room's camera picture)
    float lensCamera[4]; //!< mode 2 (twice as big through a lens): fx fy cx cy
    float lensRadial[4]; //!< k1 k2 k3 k4
    float lensMore[4]; //!< k5 k6 p1 p2
    float focal; //!< the pinhole picture's focal length
    float feather; //!< the picture's edges faded out over this share of each side (an opaque one, NV12)
    float pad[2];
    float rowsTurn[4]; //!< a rolling shutter's turn over its rows, top to bottom (camera axes), radians
    float view[4]; //!< shown in front of the eyes: the camera's turn since it was taken (quaternion, camera axes)
};

static_assert(sizeof(DownsampleParams) == 128, "resample.comp's push constants: its vec4s at 32, 48, 64, 96, 112, its focal at 80");

const uint32_t kDownsampleRgba8[] =
#include "resample_rgba8.spv.h"
    ;
const uint32_t kDownsampleRgba16f[] =
#include "resample_rgba16f.spv.h"
    ;

//! A window's 3D (video3d_probe.comp): its picture made small and SDR for the depth model.
struct ProbeParams {
    int32_t pictureSize[2];
    int32_t probeSize[2];
    uint32_t encoding; //!< 0 linear values, 1 sRGB, 2 PQ
    float whiteNits; //!< PQ: SDR's white in it
};
//! The right eye's picture (video3d_warp.comp).
struct WarpParams {
    int32_t pictureSize[2];
    int32_t copySize[2];
    int32_t shiftSize[2];
    float share; //!< of the shift, this eye's: -0.5 the left eye, 0.5 the right
    int32_t mode; //!< 0: the picture's pixels to where their depth sends them (the eye's keys); 1: the eye's pixels; 2: the guide
    int32_t film[4]; //!< the film's box in the depth's pixels (left, top, right, bottom, inclusive): no shift outside it
    int32_t view[4]; //!< the picture as a part of a larger one (a recording's replay of a crop): origin, its size; 0: itself
    int32_t debug; //!< the shader's diagnostics into its Debug buffer (0: none)
    int32_t pad[3];
    int32_t debugRect[4]; //!< where (x, y, width, height in the picture's pixels)
};
static_assert(sizeof(WarpParams) == 96, "video3d_warp.comp's push constants");
const uint32_t kVideo3dProbeRgba8[] =
#include "video3d_probe_rgba8.spv.h"
    ;
const uint32_t kVideo3dProbeRgba16f[] =
#include "video3d_probe_rgba16f.spv.h"
    ;
// Rift Home 0.1.2's warp (each eye pixel's colour from along its row, at the shift there, enlarged bilinearly), with
// Video3d::ClassicParallax's shift.
const uint32_t kVideo3dWarpRgba8[] =
#include "video3d_warp_classic_rgba8.spv.h"
    ;
const uint32_t kVideo3dWarpRgba16f[] =
#include "video3d_warp_classic_rgba16f.spv.h"
    ;
//! video3d_warp_classic.comp's push constants.
struct ClassicWarpParams {
    int32_t pictureSize[2];
    int32_t copySize[2];
    int32_t shiftSize[2];
    float share; //!< of the shift, this eye's: -0.5 the left eye, 0.5 the right
};
static_assert(sizeof(ClassicWarpParams) == 28, "video3d_warp_classic.comp's push constants");

/*!
 * A live room's camera's place on the headset (liveRoom.cameraOffset: [x, y, z], metres in the head's axes: x right, y up,
 * z back, from the eyes' middle); unless set, 7 cm before the eyes' middle (a camera on the headset's front).
 */
Spatial::Vec3 liveCameraOffset(const QJsonObject &liveRoom)
{
    const QJsonArray offset = liveRoom.value(QStringLiteral("cameraOffset")).toArray();
    if (offset.size() != 3) {
        return {0.0f, 0.0f, -0.07f};
    }
    const auto metres = [&](int i) {
        return float(std::clamp(offset.at(i).toDouble(0.0), -0.3, 0.3));
    };
    return {metres(0), metres(1), metres(2)};
}

bool fenceSignalled(int fd)
{
    pollfd p{fd, POLLIN, 0};
    return ::poll(&p, 1, 0) > 0;
}

/*!
 * Where each window sits around the user (its centre's angle, positive to the right): as visionOS lays windows out,
 * side by side at the same distance, each turned to face the user. The lowest slot is in front; odd slots go on the
 * right and even ones on the left, each next to the previous one on its side.
 */
std::map<int, float> layoutAngles(std::vector<WindowPlacement> windows, float pixelsPerMeter, float distance, float gapDegrees)
{
    std::sort(windows.begin(), windows.end(), [](const WindowPlacement &a, const WindowPlacement &b) {
        return a.slot < b.slot;
    });
    const float gap = gapDegrees * float(M_PI) / 180.0f;
    std::map<int, float> angles;
    float right = 0.0f;
    float left = 0.0f;
    bool first = true;
    for (const WindowPlacement &window : windows) {
        const float half = std::atan((window.width / pixelsPerMeter / 2.0f) / distance);
        float angle = 0.0f;
        if (first) {
            right = half;
            left = -half;
            first = false;
        } else if (window.slot % 2 == 1) {
            angle = right + gap + half;
            right = angle + half;
        } else {
            angle = left - gap - half;
            left = angle - half;
        }
        angles[window.windowId] = angle;
    }
    return angles;
}

const char *stateName(XrSessionState state)
{
    switch (state) {
    case XR_SESSION_STATE_IDLE:
        return "idle";
    case XR_SESSION_STATE_READY:
        return "ready";
    case XR_SESSION_STATE_SYNCHRONIZED:
        return "synchronized";
    case XR_SESSION_STATE_VISIBLE:
        return "visible";
    case XR_SESSION_STATE_FOCUSED:
        return "focused";
    case XR_SESSION_STATE_STOPPING:
        return "stopping";
    case XR_SESSION_STATE_LOSS_PENDING:
        return "loss pending";
    case XR_SESSION_STATE_EXITING:
        return "exiting";
    default:
        return "unknown";
    }
}

Spatial::Pose toPose(const XrPosef &p)
{
    return {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}, {p.position.x, p.position.y, p.position.z}};
}

XrPosef toXr(const Spatial::Pose &p)
{
    XrPosef x;
    x.orientation = {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w};
    x.position = {p.position.x, p.position.y, p.position.z};
    return x;
}

//! An orientation whose forward (-Z) is @p direction, upright.
Spatial::Quat lookAlong(Spatial::Vec3 direction)
{
    const Spatial::Vec3 z = (direction * -1.0f).normalized();
    Spatial::Vec3 x = Spatial::Vec3{0.0f, 1.0f, 0.0f}.cross(z).normalized();
    if (x.length() < 0.5f) {
        x = {1.0f, 0.0f, 0.0f};
    }
    return Spatial::Quat::fromBasis(x, z.cross(x), z);
}

float deadzone(float v)
{
    return std::fabs(v) < 0.15f ? 0.0f : v;
}

//! The cursor: a soft white dot with a dark rim (visible on white too), premultiplied RGBA8.
QByteArray cursorPixels(int size, const QColor &colour)
{
    QByteArray px(size * size * 4, '\0');
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float r = std::hypot(x + 0.5f - size / 2.0f, y + 0.5f - size / 2.0f) / (size / 2.0f);
            const float core = std::clamp((0.55f - r) / 0.08f, 0.0f, 1.0f);
            const float rim = std::clamp((0.78f - r) / 0.08f, 0.0f, 1.0f) * 0.55f;
            const float alpha = std::max(core * 0.95f, rim);
            const float lit = core * 0.95f; // the pointer's colour (premultiplied), its rim dark
            uchar *p = reinterpret_cast<uchar *>(px.data()) + (y * size + x) * 4;
            p[0] = uchar(std::lround(lit * colour.redF() * 255.0f));
            p[1] = uchar(std::lround(lit * colour.greenF() * 255.0f));
            p[2] = uchar(std::lround(lit * colour.blueF() * 255.0f));
            p[3] = uchar(std::lround(alpha * 255.0f));
        }
    }
    return px;
}

//! The beam: in its colour (light blue-white unless Settings say), brightest at the controller (bottom row), fading
//! along its length but visible up to the window.
QByteArray beamPixels(int width, int height, const QColor &colour)
{
    QByteArray px(width * height * 4, '\0');
    for (int y = 0; y < height; ++y) {
        const float along = 1.0f - (y + 0.5f) / height; // 0 at the far end (top), 1 at the controller
        for (int x = 0; x < width; ++x) {
            const float across = (x + 0.5f) / width - 0.5f;
            const float alpha = (0.3f + 0.5f * std::pow(along, 1.2f)) * std::exp(-(across * across) / (2.0f * 0.18f * 0.18f));
            uchar *p = reinterpret_cast<uchar *>(px.data()) + (y * width + x) * 4;
            p[0] = uchar(std::lround(alpha * colour.redF() * 255.0f));
            p[1] = uchar(std::lround(alpha * colour.greenF() * 255.0f));
            p[2] = uchar(std::lround(alpha * colour.blueF() * 255.0f));
            p[3] = uchar(std::lround(alpha * 255.0f));
        }
    }
    return px;
}

constexpr uint64_t kCursorLayer = ~0ull - 1;
constexpr uint64_t kBeamLayer = ~0ull - 2;
constexpr uint64_t kEnvironmentLayer = ~0ull - 3;

//! A swapchain's side for a picture @p pixels long: an eighth more, in steps of 16 (kept while the picture still fits).
constexpr int roomySwapchainSide(int pixels)
{
    return (pixels + pixels / 8 + 15) / 16 * 16;
}
constexpr uint64_t kKeyboardLayer = ~0ull - 4;
constexpr uint64_t kKeyHoverLayer = ~0ull - 5;
constexpr uint64_t kKeyPressLayer = ~0ull - 6;
constexpr uint64_t kLauncherLayer = ~0ull - 7;
constexpr uint64_t kKeyboardBarLayer = ~0ull - 8;
constexpr uint64_t kDockLayer = ~0ull - 9;
constexpr uint64_t kHomePlateLayer = ~0ull - 10;
constexpr uint64_t kFocusDotLayer = ~0ull - 11;
constexpr uint64_t kDockBarLayer = ~0ull - 12;
constexpr uint64_t kNoteCardLayer = ~0ull - 13; //!< the newest notification's card
constexpr uint64_t kNoteListLayer = ~0ull - 14; //!< the dock's list of notifications
constexpr uint64_t kDragLayer = ~0ull - 15; //!< what a drag and drop carries, beside the cursor
constexpr size_t kMaxBlurredLayers = 4; //!< the runtime's backdrop blur, per view
//! New swapchains a frame, at most (each costs the runtime 1-14 ms; Home opening asked for 10-12 at once and its frame
//! took 20-35 ms; a 4K HDR video starting in a browser asked for 9 within seconds, two a frame took 19 ms; a window
//! opening with all of its own in one frame made a 45 ms frame and skipped refreshes): the others wait a frame.
constexpr int kNewSwapchainsAFrame = 1;
//! Layers set up a frame, at most: a new swapchain or a spare taken, each with its own pass image (a window reopened
//! with its frame took 11 spares in two frames, 12.9 ms of image allocation in one frame): the others wait a frame.
constexpr int kLayerSetupsAFrame = 2;
constexpr uint64_t kHintLayer = ~0ull - 16; //!< a short message in front of the user (game mode's way out)
constexpr uint64_t kLensTestLayer = ~0ull - 17; //!< the lens test's picture (Settings), shown to each eye on its axis
constexpr uint64_t kLiveRoomLayer = ~0ull - 18; //!< a live room's newest picture (experimental)
constexpr uint64_t kLiveSurroundLayer = ~0ull - 19; //!< around a live room's picture: its colours, softly, all around
//! The lens angles a measure of a live room's camera may give (a measure outside them is a bad one).
constexpr float kLiveLensLeast = 25.0f;

constexpr float kLiveLensMost = 150.0f; // a 120-degree (diagonal) wide lens measures about 102 across
constexpr float kLensTestDistance = 1.0f; //!< metres: the lens test's picture from each eye (its size is its angle)
constexpr auto kLensTestLongest = std::chrono::minutes(2); //!< the lens test ends by itself (controllers off: no button)
constexpr float kNoteCardDistance = 0.75f; //!< metres: a new notification's card, from the eyes
constexpr float kNoteCardBelowGaze = 0.21f; //!< radians (12 degrees) below where the user looks
constexpr float kDockBarWidth = 0.16f; //!< metres: the dock's grab bar, under it
constexpr float kDockBarGap = 0.02f;
// Where the dock may be put (it should always open near the user; moved far by mistake it must not become useless):
// its distance, height and angle from the gaze stay within these.
constexpr float kDockMinDistance = 0.45f;
constexpr float kDockMaxDistance = 1.1f;
constexpr float kDockLowest = -0.75f; //!< metres below the eyes
constexpr float kDockTiltFromDegrees = 40.0f; //!< gaze above the horizon from which the dock opens below the gaze tilted with it (lying back)
constexpr float kDockHighest = 0.05f;
//! The Rift CV1's panel, a view (pixels): the runtime's picture is Picture quality's percent of it a side.
constexpr int kPanelWidth = 1080;
constexpr int kPanelHeight = 1200;
constexpr float kDockMaxAzimuth = 0.7f; //!< radians (40 degrees) either side of the gaze
constexpr float kKeyboardBarWidth = 0.18f; //!< metres: the keyboard's grab bar, under it
constexpr float kKeyboardBarGap = 0.022f;
//! The window frame's layers: kChromeBase - windowId * 16 - part.
constexpr uint64_t kChromeBase = ~0ull - 1024;
//! The controls that show together are one layer each (a strip; one layer each, the runtime's work went up with the
//! count: a window pointed at had 13): the menu (frosted), the top, the side and the bottom; the rest come and go.
enum ChromePart {
    kMenuPart,
    kLabelPart,
    kTopStrip, //!< the padlock, the curvature slider (track, knob, flat dot), the resize button
    kSideStrip, //!< the tilt bar and its reset dot
    kBottomStrip, //!< the grab bar and the scale handle
    kStatsPart, //!< the window's numbers above the resize button
    kAspectPart, //!< cinema mode's row of shapes under the screen
    kChromeParts,
};

uint64_t chromeLayer(int windowId, int part)
{
    return kChromeBase - uint64_t(windowId) * 16 - uint64_t(part);
}

/*!
 * Rift Home's own pictures (the frame's parts, the dock, cards, the keyboard, the launcher): an outline as a window's,
 * their outermost pixel ring clear. Not the room (a panorama), the ray and cursor (soft already), the lens test (exact).
 */
bool ownArtLayer(uint64_t id)
{
    return id >= ~0ull - (1ull << 40) && id != kEnvironmentLayer && id != kBeamLayer && id != kCursorLayer && id != kLensTestLayer
        && id != kLiveRoomLayer && id != kLiveSurroundLayer;
}

/*!
 * A photo made into a room around the user (the photo on a curved screen felt like a distant background, not
 * encompassing): an equirectangular panorama, 360 x 180 degrees, with the photo spanning
 * @p spanDegrees in front (its middle a little below the horizon, edges feathered) and the rest the same room as a soft,
 * dimmed glow (the photo and its mirror image, blurred), so nothing is black and there is no edge to see.
 */
QImage panoramaFromPhoto(const QImage &photo, float spanDegrees, int width)
{
    const int height = width / 2;
    QImage pano(width, height, QImage::Format_RGBA8888_Premultiplied);
    QPainter p(&pano);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    // The glow: photo and mirror side by side (no seam behind), blurred by shrinking and growing, dimmed.
    QImage strip(photo.width() * 2, photo.height(), QImage::Format_RGBA8888_Premultiplied);
    {
        QPainter s(&strip);
        s.drawImage(0, 0, photo);
        s.drawImage(photo.width(), 0, photo.flipped(Qt::Horizontal));
    }
    // Grown back in steps: one bilinear step from so few pixels shows blocks.
    QImage glow = strip.scaled(48, 24, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    for (int w = 192; w < width; w *= 4) {
        glow = glow.scaled(w, w / 2, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }
    glow = glow.scaled(width, height, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    // The photo's half centred in front (the panorama's middle), its mirror behind, wrapping around.
    p.drawImage(QRect(width / 4, 0, width, height), glow);
    p.drawImage(QRect(width / 4 - width, 0, width, height), glow);
    p.fillRect(pano.rect(), QColor(0, 0, 0, 120));
    // The photo in front, as many degrees tall as its shape gives (equirectangular pixels are square in degrees).
    const int w = int(width * spanDegrees / 360.0f);
    const int h = w * photo.height() / photo.width();
    QImage front = photo.scaled(w, h, Qt::IgnoreAspectRatio, Qt::SmoothTransformation).convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    {
        // Feathered edges: alpha ramps over 9 % of each side.
        QPainter f(&front);
        f.setCompositionMode(QPainter::CompositionMode_DestinationIn);
        QLinearGradient across(0, 0, w, 0);
        across.setColorAt(0.0, QColor(0, 0, 0, 0));
        across.setColorAt(0.09, QColor(0, 0, 0, 255));
        across.setColorAt(0.91, QColor(0, 0, 0, 255));
        across.setColorAt(1.0, QColor(0, 0, 0, 0));
        f.fillRect(front.rect(), across);
        QLinearGradient down(0, 0, 0, h);
        down.setColorAt(0.0, QColor(0, 0, 0, 0));
        down.setColorAt(0.09, QColor(0, 0, 0, 255));
        down.setColorAt(0.91, QColor(0, 0, 0, 255));
        down.setColorAt(1.0, QColor(0, 0, 0, 0));
        f.fillRect(front.rect(), down);
    }
    const int below = int(width / 360.0f * 4.0f); // its middle 4 degrees below the horizon
    p.drawImage((width - w) / 2, (height - h) / 2 + below, front);
    p.end();
    return pano;
}


//! Pixels Rift Home draws itself (premultiplied RGBA8888, sRGB values) as a buffer for a layer.
std::unique_ptr<BufferHandoff> rgbaBuffer(QByteArray pixels, int width, int height, int stride)
{
    auto buffer = std::make_unique<BufferHandoff>();
    buffer->kind = BufferHandoff::Kind::Shm;
    buffer->drmFormat = DRM_FORMAT_ABGR8888;
    buffer->width = width;
    buffer->height = height;
    buffer->stride = stride;
    buffer->pixels = std::move(pixels);
    // Drawn with sRGB's own curve (Qt's): shown exactly so, not as an untagged app's window (gamma 2.2).
    Color::SurfaceColorDescription srgb;
    srgb.tagged = true;
    srgb.transferNamed = WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_COMPOUND_POWER_2_4;
    srgb.primariesNamed = WP_COLOR_MANAGER_V1_PRIMARIES_SRGB;
    buffer->plan = Color::planLayer(srgb, Color::PixelKind::Unorm8);
    buffer->alpha = true;
    return buffer;
}

//! A camera's picture as it was decoded (NV12: @p width x @p height luma rows, then the interleaved chroma rows),
//! converted on the GPU (the window pass): a third of the bytes of RGBA, no conversion on the CPU.
std::unique_ptr<BufferHandoff> nv12Buffer(QByteArray planes, int width, int height)
{
    auto buffer = rgbaBuffer(std::move(planes), width, height, width);
    buffer->drmFormat = DRM_FORMAT_NV12;
    // Opaque as decoded, but shown with alpha: its lens pass fades its edges and clears the pinhole picture's margins
    // beyond the camera's (without it they were black bands).
    buffer->alpha = true;
    return buffer;
}

/*!
 * A camera's HDR picture (P010: 16-bit luma rows, then interleaved chroma rows; BT.2020, PQ, its peak and average
 * light): decoded on the GPU as a client's HDR video is, and described to the runtime as HDR (its peak as MaxCLL).
 */
std::unique_ptr<BufferHandoff> p010Buffer(QByteArray planes, int width, int height, float maxNits, float maxFallNits)
{
    auto buffer = rgbaBuffer(std::move(planes), width, height, width * 2);
    buffer->drmFormat = DRM_FORMAT_P010;
    Color::SurfaceColorDescription hdr;
    hdr.tagged = true;
    hdr.transferNamed = WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ;
    hdr.primariesNamed = WP_COLOR_MANAGER_V1_PRIMARIES_BT2020;
    if (maxNits > 0.0f) {
        hdr.hasMasteringLuminance = true;
        hdr.masteringMinNits = 0.0f;
        hdr.masteringMaxNits = maxNits;
        hdr.maxCllNits = maxNits;
    }
    hdr.maxFallNits = maxFallNits;
    buffer->plan = Color::planLayer(hdr, Graphics::pixelKind(DRM_FORMAT_P010));
    buffer->alpha = true; // its lens pass fades its edges (as NV12's)
    return buffer;
}

//! Rift Home's OpenXR application name, as the runtime's app list (the Rift panel, libmonado) shows it;
//! RIFT_HOME_XR_APP_NAME: another (a second Rift Home as "another VR app" in checks).
std::string appName()
{
    const QByteArray chosen = qgetenv("RIFT_HOME_XR_APP_NAME");
    return chosen.isEmpty() ? std::string("Rift Home VR") : chosen.toStdString();
}

std::unique_ptr<BufferHandoff> imageBuffer(const QImage &image, bool opaque = false)
{
    auto buffer = rgbaBuffer(QByteArray(reinterpret_cast<const char *>(image.constBits()), image.sizeInBytes()), image.width(),
                             image.height(), int(image.bytesPerLine()));
    if (opaque) {
        buffer->drmFormat = DRM_FORMAT_XBGR8888; // the same bytes, alpha ignored: an opaque layer
        buffer->alpha = false;
    }
    return buffer;
}

const char *controlName(Spatial::FrameControl control)
{
    switch (control) {
    case Spatial::FrameControl::Follow:
        return "follow";
    case Spatial::FrameControl::Main:
        return "make main";
    case Spatial::FrameControl::Pin:
        return "pin";
    case Spatial::FrameControl::Size:
        return "size";
    case Spatial::FrameControl::Close:
        return "close";
    case Spatial::FrameControl::Tilt:
        return "tilt";
    case Spatial::FrameControl::ResetTilt:
        return "reset tilt";
    case Spatial::FrameControl::Curve:
        return "curve";
    case Spatial::FrameControl::ResetCurve:
        return "flat";
    case Spatial::FrameControl::Minimize:
        return "minimize";
    case Spatial::FrameControl::Resize:
        return "resize";
    case Spatial::FrameControl::Lock:
        return "lock";
    case Spatial::FrameControl::AspectOriginal:
        return "shape Original (the film's own)";
    case Spatial::FrameControl::Aspect43:
        return "shape Classic 4:3";
    case Spatial::FrameControl::AspectImaxFilm:
        return "shape IMAX film 1.43:1";
    case Spatial::FrameControl::Aspect16x9:
        return "shape TV 16:9";
    case Spatial::FrameControl::Aspect185:
        return "shape Widescreen 1.85:1";
    case Spatial::FrameControl::AspectImax:
        return "shape IMAX 1.90:1";
    case Spatial::FrameControl::Aspect2:
        return "shape Streaming 2:1";
    case Spatial::FrameControl::Aspect239:
        return "shape Scope 2.39:1";
    case Spatial::FrameControl::ColourOriginal:
        return "colours Original";
    case Spatial::FrameControl::ColourVibrant:
        return "colours Vibrant";
    case Spatial::FrameControl::Keyboard:
        return "keyboard";
    case Spatial::FrameControl::Cinema:
        return "cinema";
    case Spatial::FrameControl::Stereo:
        return "3D";
    case Spatial::FrameControl::Grab:
        return "grab bar";
    case Spatial::FrameControl::Scale:
        return "scale";
    case Spatial::FrameControl::None:
        break;
    }
    return "none";
}

int menuIndex(Spatial::FrameControl control)
{
    for (int i = 0; i < Spatial::menuButtons(); ++i) {
        if (Spatial::menuControl(i) == control) {
            return i;
        }
    }
    return -1;
}
constexpr int kCursorSize = 64;
constexpr int kBeamWidth = 16;
constexpr int kBeamHeight = 256;

struct SurfaceLayer {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkFormat storage = VK_FORMAT_UNDEFINED; //!< the pass image's format
    int width = 0;
    int height = 0;
    std::vector<VkImage> images;
    bool hasImage = false;
    Color::LayerHdrDescription hdr;
    bool alpha = false;
    // Shared-memory buffers go through this host-visible buffer into a device image the pass samples.
    VkImage sourceImage = VK_NULL_HANDLE;
    VkDeviceMemory sourceMemory = VK_NULL_HANDLE;
    VkFormat sourceFormat = VK_FORMAT_UNDEFINED;
    int sourceWidth = 0;
    int sourceHeight = 0;
    VkImage sourceChroma = VK_NULL_HANDLE; //!< an NV12 buffer's chroma plane (R8G8, half size) beside sourceImage
    VkDeviceMemory sourceChromaMemory = VK_NULL_HANDLE;
    // The window pass writes here (storage), then it is copied into the swapchain image. The picture (width x height)
    // in its top-left part: made for the whole buffer (passWidth x passHeight), a crop of it (a video scrolled partly out
    // of its page) changes size every frame.
    VkImage passImage = VK_NULL_HANDLE;
    VkDeviceMemory passMemory = VK_NULL_HANDLE;
    int passWidth = 0;
    int passHeight = 0;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    VkDeviceSize stagingSize = 0;
    void *stagingMapped = nullptr;
    // Sharp at a distance: the pass image keeps the full-size picture; a layer shown smaller than its
    // pixels shows an area-filtered copy (made in scaledImage) in the swapchain image's top-left corner instead.
    uint32_t drmFormat = 0; //!< the client's buffer's (its depth, as the window's numbers say)
    int level = 0; //!< Spatial::Sharpness level shown (0: full size)
    uint32_t edges = 0; //!< the image's sides on its window's outline (1 left, 2 top, 4 right, 8 bottom): kept clear
    float sharpen = 0.0f; //!< its enlarged copy sharpened this much (a live room's camera picture)
    float wantLevel = 0.0f; //!< the level wanted where it was shown last frame (the nearest of its places)
    std::optional<LiveRoomLens> lens; //!< a live room's camera picture: made a pinhole's in its enlarged copy
    std::array<float, 3> rowsTurn{}; //!< and its rolling shutter's rows taken back (DownsampleParams::rowsTurn)
    std::array<float, 4> view{0.0f, 0.0f, 0.0f, 1.0f}; //!< and the camera's turn since (DownsampleParams::view)
    //! A backdrop's place in the room for the picture made with @c view (where the head looked when it was taken), and
    //! the one for the picture its swapchain shows now (set as that picture is made).
    std::optional<Spatial::Pose> viewPose;
    std::optional<Spatial::Pose> shownPose;
    int shownWidth = 0; //!< the part of the swapchain image the layer shows
    int shownHeight = 0;
    int swapWidth = 0; //!< the swapchain's size: the buffer's, twice it for the enlarged copy (Sharpness::kUpLevel)
    int swapHeight = 0;
    VkImage scaledImage = VK_NULL_HANDLE; //!< the smaller or enlarged copy
    VkDeviceMemory scaledMemory = VK_NULL_HANDLE;
    int scaledWidth = 0;
    int scaledHeight = 0;
    // What recordShow put into its swapchain image last: from which image (the pass image or the copy), the picture's
    // size in it, and the part copied (the picture and the column and row repeating its edge).
    VkImage shownSource = VK_NULL_HANDLE;
    int shownPictureWidth = 0;
    int shownPictureHeight = 0;
    uint32_t shownCopyWidth = 0;
    uint32_t shownCopyHeight = 0;
};

//! A layer of the frame as sent, kept for a screenshot: where it is, and which of Rift Home's images it shows.
struct ShotLayer {
    const SurfaceLayer *layer = nullptr;
    Xr::ViewShot::Kind kind = Xr::ViewShot::Kind::Quad;
    Spatial::Pose pose; //!< as sent (the recline applied), in the room or, head locked, in the head's space
    bool headLocked = false;
    float width = 0.0f; //!< quad size, metres
    float height = 0.0f;
    float radius = 0.0f; //!< cylinder and equirect
    float centralAngle = 0.0f;
    float aspectRatio = 1.0f;
    float upperAngle = 0.0f; //!< equirect
    float lowerAngle = 0.0f;
    float scale[4] = {1.0f, 1.0f, 1.0f, 1.0f}; //!< colour scale (the fade, the room's brightness)
    XrRect2Di rect{}; //!< the part of its swapchain image shown (a quad's; none: all of it)
    std::array<float, 4> part{0.0f, 0.0f, 1.0f, 1.0f}; //!< and of its picture, for one eye (3D): left, top, right, bottom
    float blurRadians = 0.0f; //!< frosted glass: the runtime's backdrop blur behind it (0: none)
    float blurSaturation = 1.0f; //!< and the rest of what chain() put in its XrCompositionLayerBackdropBlurMNDX
    float blurTint[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float blurMaskAlpha = 1.0f;
};

/*!
 * A client dmabuf imported once and kept while the client keeps the buffer, as wlroots and KWin keep theirs: importing
 * each 4K video frame anew (and freeing it) cost 1-13 ms a frame. Dropped when the client destroys the
 * buffer, and when unused for a while: a client may keep buffers it never shows again (Firefox keeps every video frame
 * buffer it made), and an import made again later costs only that import.
 */
struct ImportedBuffer {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImage chroma = VK_NULL_HANDLE; //!< P010's or NV12's second plane
    VkDeviceMemory chromaMemory = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED; //!< the first image's
    std::chrono::steady_clock::time_point used;
};

/*!
 * What a client dmabuf's import is kept under: the memory it shows (each plane's dma-buf, by the kernel's identity of
 * it, and where in it), not the client's buffer object. Firefox makes new buffers for the same decoded frames at every
 * seek: imported once per frame memory, a seek costs no import, and NVIDIA's driver, which kept a little
 * more for each import, keeps nothing more. Safe to reuse: while an import holds a dma-buf, its identity is not reused.
 * Empty: not keyed (a plane that cannot be looked at).
 */
std::string importKey(const BufferHandoff &buffer, VkFormat first, bool yuv)
{
    std::string key = std::to_string(buffer.drmFormat) + ':' + std::to_string(buffer.width) + 'x' + std::to_string(buffer.height) + ':'
        + std::to_string(int(first)) + (yuv ? "y" : "");
    for (const DmabufPlane &plane : buffer.planes) {
        struct stat st{};
        if (plane.fd < 0 || ::fstat(plane.fd, &st) != 0) {
            return {};
        }
        key += '|' + std::to_string(st.st_dev) + '.' + std::to_string(st.st_ino) + '@' + std::to_string(plane.offset) + '/'
            + std::to_string(plane.stride) + '/' + std::to_string(plane.modifier);
    }
    return key;
}

/*!
 * New client buffers imported on a thread of their own, asked for as the app attaches them (the Wayland thread asks,
 * through LayerBridge): a first import of a video frame took 5-17 ms on NVIDIA (once 163), too long for a frame of
 * 11. The frame thread collects what is done into its importCache (by importKey); a picture whose memory
 * is not imported yet waits a frame. Bounded: at most @p kept results wait to be collected (older ones are freed).
 */
class Importer
{
public:
    //! The import itself (Impl's, thread-safe: Vulkan objects of their own) and its undoing.
    using ImportFn = std::function<std::optional<ImportedBuffer>(const BufferHandoff &buffer, VkFormat first, bool yuv)>;
    using DropFn = std::function<void(const ImportedBuffer &imported)>;
    using Result = std::pair<std::string, std::optional<ImportedBuffer>>; //!< by importKey; nullopt: it failed

    Importer(std::set<int64_t> swapchainFormats, ImportFn import, DropFn drop, size_t kept)
        : m_formats(std::move(swapchainFormats))
        , m_import(std::move(import))
        , m_drop(std::move(drop))
        , m_kept(kept)
    {
        m_thread = std::thread([this] {
            pthread_setname_np(pthread_self(), "rh-import"); // (top and nvtop name it)
            work();
        });
    }
    ~Importer()
    {
        {
            std::lock_guard lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        m_thread.join();
        for (const std::function<void()> &free : m_frees) {
            free(); // every free asked for runs, before the device goes
        }
        for (const auto &[key, result] : m_done) {
            if (result) {
                m_drop(*result);
            }
        }
    }

    //! Any thread: @p free (Vulkan objects nothing uses any more) run on the worker thread, in order; at once if stopping.
    void post(std::function<void()> free)
    {
        {
            std::lock_guard lock(m_mutex);
            if (!m_stop) {
                m_frees.push_back(std::move(free));
                m_wake.notify_one();
                return;
            }
        }
        free();
    }
    Importer(const Importer &) = delete;
    Importer &operator=(const Importer &) = delete;

    //! Any thread: @p buffer's memory (a dmabuf) imported, unless the frame thread holds it already (held()), or it was
    //! asked for and not collected yet.
    void request(const BufferHandoff &buffer)
    {
        if (buffer.kind != BufferHandoff::Kind::Dmabuf || buffer.planes.empty()) {
            return;
        }
        const std::optional<Target> target = chooseTarget(buffer.plan, buffer.drmFormat, m_formats, buffer.kind == BufferHandoff::Kind::Shm);
        if (!target) {
            return;
        }
        const bool yuv = yuvDmabuf(*target, buffer);
        const VkFormat first = yuv ? lumaFormat(buffer.drmFormat) : target->source;
        std::string key = importKey(buffer, first, yuv);
        if (key.empty()) {
            return;
        }
        {
            std::lock_guard lock(m_mutex);
            if (m_stop || m_asked.contains(key) || m_held.contains(key)) {
                return;
            }
        }
        // Its own descriptors: the client's buffer may be released (and its handoff closed) before the import runs.
        auto copy = std::make_unique<BufferHandoff>();
        copy->kind = BufferHandoff::Kind::Dmabuf;
        copy->drmFormat = buffer.drmFormat;
        copy->modifier = buffer.modifier;
        copy->width = buffer.width;
        copy->height = buffer.height;
        copy->bufferId = buffer.bufferId;
        for (const DmabufPlane &plane : buffer.planes) {
            DmabufPlane own = plane;
            own.fd = fcntl(plane.fd, F_DUPFD_CLOEXEC, 0);
            if (own.fd < 0) {
                return; // (copy closes what it has)
            }
            copy->planes.push_back(own);
        }
        {
            std::lock_guard lock(m_mutex);
            if (m_stop || m_held.contains(key) || !m_asked.insert(key).second) {
                return;
            }
            m_jobs.push_back({std::move(copy), first, yuv, std::move(key)});
        }
        m_wake.notify_one();
    }

    //! Frame thread: the imports done since the last call. Their memory may be asked for again.
    std::vector<Result> collect()
    {
        std::lock_guard lock(m_mutex);
        std::vector<Result> done;
        done.swap(m_done);
        for (const auto &[key, result] : done) {
            m_asked.erase(key);
            if (result) {
                m_held.insert(key); // the frame thread keeps it (importCache) until it says otherwise (released())
            }
        }
        return done;
    }

    //! Frame thread: it holds @p key's import (made there), or has let it go: asked for again after that only.
    void held(const std::string &key)
    {
        std::lock_guard lock(m_mutex);
        m_held.insert(key);
    }
    void released(const std::string &key)
    {
        std::lock_guard lock(m_mutex);
        m_held.erase(key);
    }

    //! Stats since the last call: imports done, their total and longest time in ms.
    std::tuple<int, double, double> takeStats()
    {
        std::lock_guard lock(m_mutex);
        return {std::exchange(m_count, 0), std::exchange(m_totalMs, 0.0), std::exchange(m_mostMs, 0.0)};
    }

private:
    struct Job {
        std::unique_ptr<BufferHandoff> buffer;
        VkFormat first = VK_FORMAT_UNDEFINED;
        bool yuv = false;
        std::string key;
    };

    void work()
    {
        std::unique_lock lock(m_mutex);
        while (true) {
            m_wake.wait(lock, [this] {
                return m_stop || !m_jobs.empty() || !m_frees.empty();
            });
            if (m_stop) {
                return; // queued jobs' descriptors close with them; frees run in the destructor
            }
            if (!m_frees.empty()) {
                std::vector<std::function<void()>> frees;
                frees.swap(m_frees);
                lock.unlock();
                for (const std::function<void()> &free : frees) {
                    free();
                }
                lock.lock();
                continue;
            }
            Job job = std::move(m_jobs.front());
            m_jobs.pop_front();
            lock.unlock();
            const auto start = std::chrono::steady_clock::now();
            std::optional<ImportedBuffer> result = m_import(*job.buffer, job.first, job.yuv);
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            job.buffer.reset(); // its descriptors closed (Vulkan has its own)
            lock.lock();
            ++m_count;
            m_totalMs += ms;
            m_mostMs = std::max(m_mostMs, ms);
            m_done.emplace_back(std::move(job.key), std::move(result));
            // Not collected (the frame thread is not taking frames): the oldest results go, so this stays bounded.
            while (m_done.size() > m_kept) {
                if (m_done.front().second) {
                    m_drop(*m_done.front().second);
                }
                m_asked.erase(m_done.front().first);
                m_done.erase(m_done.begin());
            }
        }
    }

    const std::set<int64_t> m_formats;
    const ImportFn m_import;
    const DropFn m_drop;
    const size_t m_kept;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<Job> m_jobs;
    std::vector<std::function<void()>> m_frees;
    std::unordered_set<std::string> m_asked; //!< queued, importing, or done and not collected
    std::unordered_set<std::string> m_held; //!< imported and kept by the frame thread (importCache)
    std::vector<Result> m_done;
    int m_count = 0;
    double m_totalMs = 0.0;
    double m_mostMs = 0.0;
    bool m_stop = false;
    std::thread m_thread; //!< last: started once everything above exists
};

/*!
 * Writes a file on a thread of its own, the newest content winning: QSaveFile waits for the disk (fsync), which took 91
 * ms on a btrfs disk in a frame (a window closing; and saves come once a second while a window is moved).
 * Destroyed: what waits is written before it goes.
 */
class FileWriter
{
public:
    FileWriter()
    {
        m_thread = std::thread([this] {
            pthread_setname_np(pthread_self(), "rh-files"); // (top and nvtop name it)
            work();
        });
    }
    ~FileWriter()
    {
        {
            std::lock_guard lock(m_mutex);
            m_stop = true;
        }
        m_wake.notify_all();
        m_thread.join();
        if (m_pending) {
            write(m_pending->first, m_pending->second);
        }
    }
    FileWriter(const FileWriter &) = delete;
    FileWriter &operator=(const FileWriter &) = delete;

    void post(const QString &path, QByteArray bytes)
    {
        {
            std::lock_guard lock(m_mutex);
            m_pending = std::make_pair(path, std::move(bytes));
        }
        m_wake.notify_one();
    }

    static void write(const QString &path, const QByteArray &bytes)
    {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QSaveFile file(path);
        if (file.open(QIODevice::WriteOnly)) {
            file.write(bytes);
            file.commit();
        }
    }

private:
    void work()
    {
        std::unique_lock lock(m_mutex);
        while (true) {
            m_wake.wait(lock, [this] {
                return m_stop || m_pending.has_value();
            });
            if (m_stop) {
                return; // the destructor writes what waits
            }
            const std::pair<QString, QByteArray> job = std::move(*m_pending);
            m_pending.reset();
            lock.unlock();
            write(job.first, job.second);
            lock.lock();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::optional<std::pair<QString, QByteArray>> m_pending;
    bool m_stop = false;
    std::thread m_thread; //!< last: started once the rest exists
};

//! The part of a layer's swapchain image it shows (the whole of it until its first copy says otherwise).
XrRect2Di shownRect(const SurfaceLayer &layer)
{
    return {{0, 0}, {layer.shownWidth > 0 ? layer.shownWidth : layer.swapWidth, layer.shownHeight > 0 ? layer.shownHeight : layer.swapHeight}};
}

} // namespace

/*!
 * The room's image: a photo or panorama (8-bit sRGB), or a Radiance HDR panorama (16-bit float, linear light: real
 * light, its windows and lamps brighter than white).
 */
struct RoomImage {
    QImage sdr;
    QByteArray halves; //!< RGBA 16-bit floats (ABGR16161616F)
    //! A room package's 3D scene (.riftroom), made ready for the GPU; null for a picture. Its sky is infinitely far.
    std::shared_ptr<Room::PreparedRoom> scene;
    float peak = 0.0f; //!< an HDR room's peak relative to white (roomPeak); 0 for a picture in SDR
    int width = 0;
    int height = 0;
    bool isNull() const
    {
        return sdr.isNull() && halves.isEmpty();
    }
};

namespace
{
std::unique_ptr<BufferHandoff> roomBuffer(const RoomImage &room); // below, with the room's loading
float roomPeak(const QByteArray &halves); // below
//! A panorama room's width: about 14 pixels a degree, just above the CV1's sharpest (about 13 at the lens centre), so
//! the room is not magnified; wider would shimmer, as the runtime samples a layer without mip levels.
constexpr int kRoomPanoramaWidth = 5120;
} // namespace

struct XrCompositor::Impl {
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace space = XR_NULL_HANDLE;
    XrSpace viewSpace = XR_NULL_HANDLE;
    bool running = false;
    bool hdrExtension = false;
    bool blurLayers = false; //!< XR_MNDX_composition_layer_backdrop_blur (RiftLinux's frosted glass)
    bool timespecTime = false; //!< XR_KHR_convert_timespec_time: the runtime's times on the monotonic clock
    bool presenceExtension = false; //!< XR_EXT_user_presence: whether the headset is worn
    bool presenceSupported = false; //!< and the headset says so (its wear sensor)
    bool everWorn = false; //!< worn since Rift Home started
    /*!
     * Started by RiftLinux because the headset was picked up (RIFTLINUX_AUTOSTART_REASON "picked up"), not put on within
     * kPickedUpWait of the session's start: Rift Home closes again (as SteamVR does). Only where the headset says
     * whether it is worn.
     */
    static constexpr std::chrono::seconds kPickedUpWait{120};
    std::optional<Clock::time_point> sessionStart;
    bool pickedUpUnworn() const
    {
        static const bool pickedUp = qEnvironmentVariable("RIFTLINUX_AUTOSTART_REASON") == QLatin1String("picked up");
        return pickedUp && presenceSupported && !everWorn && sessionStart && Clock::now() - *sessionStart > kPickedUpWait;
    }
    PFN_xrConvertTimeToTimespecTimeKHR timeToTimespec = nullptr;
    PFN_xrConvertTimespecTimeToTimeKHR timespecToTime = nullptr;
    //! @p time (the steady clock's, the monotonic one) as the runtime's, where the runtime converts it.
    std::optional<XrTime> runtimeTime(Clock::time_point time) const
    {
        const auto since = std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
        const timespec ts{time_t(since / 1000000000), long(since % 1000000000)};
        XrTime out = 0;
        if (!timespecToTime || XR_FAILED(timespecToTime(instance, &ts, &out))) {
            return std::nullopt;
        }
        return out;
    }
    //! @p time (the runtime's) on the steady clock (the monotonic one), where the runtime converts it.
    std::optional<Clock::time_point> steadyTime(XrTime time) const
    {
        timespec ts{};
        if (!timeToTimespec || XR_FAILED(timeToTimespec(instance, time, &ts))) {
            return std::nullopt;
        }
        return Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::seconds(ts.tv_sec) + std::chrono::nanoseconds(ts.tv_nsec)));
    }
    bool liveClockSaid = false;
    bool cylinderLayers = false; //!< XR_KHR_composition_layer_cylinder (photo environments)
    bool equirectLayers = false; //!< XR_KHR_composition_layer_equirect2 (panorama environments)
    bool colorScaleLayers = false; //!< XR_KHR_composition_layer_color_scale_bias (fading windows, dimming the room)
    bool environmentPanorama = false;
    RoomImage environmentImage; //!< loaded at start, uploaded with the first frame
    uint32_t maxLayers = 16;

    VkInstance vkInstance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    // Windows' 3D eyes: their own command buffer, fence and descriptor sets, sent after the copies and not waited for
    // (they read only Rift Home's own images; the runtime waits for this queue's work at the frame's end). The next
    // frame waits for them before it records or frees anything (normally done long before).
    VkCommandBuffer eyeCmd = VK_NULL_HANDLE;
    VkFence eyeFence = VK_NULL_HANDLE;
    VkDescriptorPool eyeDescriptorPool = VK_NULL_HANDLE;
    bool eyeWorkPending = false;
    std::vector<VkImageView> eyeViews; //!< the eyes' work's image views, destroyed once it is done
    double eyeWaitSum = 0.0; //!< (10 s) the frames' waits for the last frame's eyes
    double eyeWaitMost = 0.0;
    int eyeWaits = 0;
    // The eyes' work on the card itself (two timestamps around it), for the log every 10 s.
    VkQueryPool eyeQueries = VK_NULL_HANDLE;
    float timestampPeriod = 0.0f; //!< nanoseconds a timestamp tick
    uint64_t timestampMask = 0;
    bool eyeTimed = false; //!< the last eyes' work wrote its timestamps
    double eyeGpuSum = 0.0;
    double eyeGpuMost = 0.0;
    int eyeGpuCount = 0;
    void waitEyeWork();
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    bool dmabufImport = false;
    bool queueFamilyForeign = false;
    PFN_vkGetMemoryFdPropertiesKHR getMemoryFdProperties = nullptr;
    // The window pass (window.comp): rounded corners, opaque formats, SDR decoding.
    VkSampler sampler = VK_NULL_HANDLE;
    VkSampler chromaSampler = VK_NULL_HANDLE; //!< bilinear: P010's half-size chroma, interpolated at its sample positions
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline pipelineRgba8 = VK_NULL_HANDLE;
    VkPipeline pipelineRgba16f = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    std::vector<VkImageView> frameViews; //!< destroyed once the frame's copies are done
    // Sharp windows near and far: the resample pass (resample.comp) and the density it aims at.
    VkDescriptorSetLayout downsampleSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout downsamplePipelineLayout = VK_NULL_HANDLE;
    VkPipeline downsampleRgba8 = VK_NULL_HANDLE;
    VkPipeline downsampleRgba16f = VK_NULL_HANDLE;
    // A window's 3D (Video3d): the probe pass (its picture small, for the depth model) and the warp pass (the right
    // eye's picture); each window with 3D on, its worker and buffers.
    VkDescriptorSetLayout probeSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout probePipelineLayout = VK_NULL_HANDLE;
    VkPipeline probeRgba8 = VK_NULL_HANDLE;
    VkPipeline probeRgba16f = VK_NULL_HANDLE;
    VkDescriptorSetLayout warpSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout warpPipelineLayout = VK_NULL_HANDLE;
    //! The warp's Debug binding while its diagnostics are off (nothing writes it).
    VkBuffer warpDebugNone = VK_NULL_HANDLE;
    VkDeviceMemory warpDebugNoneMemory = VK_NULL_HANDLE;
    VkPipeline warpRgba8 = VK_NULL_HANDLE;
    VkPipeline warpRgba16f = VK_NULL_HANDLE;
    bool video3dPipelines = false;
    //! A buffer the CPU reads or writes (host-visible, coherent; mapped while it lives).
    struct HostBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void *mapped = nullptr;
        VkDeviceSize size = 0;
    };
    //! A picture a window's video showed (a copy of what its swapchain got: recordShow), kept with its probe's id.
    struct KeptPicture {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkFormat storage = VK_FORMAT_UNDEFINED;
        int width = 0; //!< as made
        int height = 0;
        int pictureWidth = 0; //!< the picture in it (its top-left part)
        int pictureHeight = 0;
        uint32_t copyWidth = 0; //!< the picture and the column and row repeating its edge
        uint32_t copyHeight = 0;
        // The eyes: the window's picture as shown when it was kept (SurfaceLayer::level's copy), made from the full-size
        // eye (the warp's) as the window's own copy is made from its full-size picture (resample.comp).
        uint32_t eyeWidth = 0; //!< each eye's swapchain: the shown copy (its picture, and the edge column and row)
        uint32_t eyeHeight = 0;
        int shownWidth = 0; //!< its picture's size in it
        int shownHeight = 0;
        int scaleMode = -1; //!< -1 the full size (the warp writes the eye), 0 smaller (area filter), 1 twice as big
        uint32_t encoding = 0; //!< DownsampleParams::encoding
        uint32_t edges = 0; //!< DownsampleParams::edges
        float sharpen = 0.0f; //!< DownsampleParams::sharpen
        uint64_t id = 0; //!< kept pictures in order; 0: none
        uint64_t probeId = 0; //!< its own probe's (its depth's id); 0: not probed
        uint64_t frame = 0; //!< when it was kept (video3dFrame)
        bool shown = false; //!< its eyes made
    };
    //! A swapchain made off the frame thread (ensureSwapchain, recordEyes): what came of it.
    struct MadeSwapchain {
        XrSwapchain swapchain = XR_NULL_HANDLE;
        std::vector<VkImage> images;
        bool ok = false;
        double ms = 0.0;
    };
    //! An image made off the frame thread (a new layer's pass image, an eye's full-size picture).
    struct PendingPassImage {
        VkFormat storage = VK_FORMAT_UNDEFINED;
        int width = 0;
        int height = 0;
        std::future<std::pair<VkImage, VkDeviceMemory>> made;
    };
    //! One eye's picture of a window's 2D video made 3D: its swapchain, and the image the warp pass writes.
    struct EyePicture {
        XrSwapchain swapchain = XR_NULL_HANDLE;
        std::vector<VkImage> images;
        VkFormat format = VK_FORMAT_UNDEFINED;
        int swapWidth = 0;
        int swapHeight = 0;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkFormat storage = VK_FORMAT_UNDEFINED;
        int width = 0;
        int height = 0;
        bool direct = false; //!< the warp writes its swapchain's images themselves (no image of its own, no copy)
        //! A new swapchain being made off the frame thread (the old one shown until both eyes' are ready).
        std::future<MadeSwapchain> making;
        int makingWidth = 0;
        int makingHeight = 0;
        VkFormat makingFormat = VK_FORMAT_UNDEFINED;
        bool makingDirect = false;
        PendingPassImage makingFull; //!< its full-size picture being made off the frame thread
        // The eye at the picture's full size (the warp's, when the window shows a smaller or larger copy of it).
        VkImage full = VK_NULL_HANDLE;
        VkDeviceMemory fullMemory = VK_NULL_HANDLE;
        VkFormat fullStorage = VK_FORMAT_UNDEFINED;
        int fullWidth = 0;
        int fullHeight = 0;
        // The warp's keys (video3d_warp.comp): for each pixel of the picture, the nearest of its pixels that landed there.
        VkBuffer keys = VK_NULL_HANDLE;
        VkDeviceMemory keysMemory = VK_NULL_HANDLE;
        VkDeviceSize keysSize = 0;
    };
    //! The runtime refused swapchains the warp may write (unordered access): the eyes go through images of their own.
    bool eyesDirectRefused = false;
    struct Video3dWindow {
        std::unique_ptr<Video3d::DepthWorker> worker;
        // Its stream and its pictures' sources (the recording, Video3d::Recorder): a new generation each reset (another
        // video, a new size, the worker made again); each copy of its surface's picture a new source, the same id for
        // its probe, its kept picture and its depth.
        int windowId = 0;
        uint32_t generation = 0;
        uint64_t sources = 0;
        uint64_t eyesColour = 0; //!< the pair in the eyes' swapchains: its colour's source
        uint64_t eyesDepth = 0; //!< and its depth's
        Video3d::StreamId stream() const
        {
            return {windowId, generation};
        }
        QString runtime; //!< the settings' when it was made (others: made again)
        QString model;
        QString cardPci;
        uint64_t surface = 0; //!< the window's largest surface: the one shown in 3D
        //! The window's other surfaces, back to front (a page around its video, captions, a player's controls): shown
        //! whole to both eyes over it (a recording's bursts copy their pictures).
        std::vector<uint64_t> others;
        bool filmTold = false; //!< its app told it shows a 3D film (PointerEvent::Type::Film3d: mpv hides what it draws over it)
        int pictureWidth = 0; //!< its picture's size (another: another video, its kind decided again)
        int pictureHeight = 0;
        //! A probe: the picture made small, read back after the frame's copies. Three, so two pictures in one frame (a
        //! 60 a second video on a 90 a second headset now and then) each get theirs, not the second only.
        struct ProbeSlot {
            HostBuffer buffer;
            QSize size;
            uint64_t id = 0;
            bool pending = false; //!< recorded this frame, to be read back and sent to the worker
        };
        std::array<ProbeSlot, 3> probeSlots;
        QSize probeSize; //!< the newest probe's size
        bool probed = false; //!< this frame's copies made one
        Clock::time_point probedAt; //!< the last probe's (at most one every kProbeEvery)
        HostBuffer shift; //!< the shift between the eyes (shiftSize), the worker's newest
        QSize shiftSize;
        bool hasShift = false;
        uint64_t probedId = 0; //!< this frame's probe's (the picture it is of, kept: kept)
        //! The pictures its video showed lately, each with its probe's id: the eyes are made from the very picture a
        //! depth is of (a moving thing's edge where its depth's is), a frame or so later.
        std::array<KeptPicture, 4> kept;
        size_t nextKept = 0;
        std::array<EyePicture, 2> eyes; //!< left, right: each its own swapchain
        bool eyesShown = false; //!< the eyes' swapchains hold a pair (made from one picture and its depth)
        XrRect2Di eyesRect{}; //!< the part of them shown
        Video3d::PictureKind kind = Video3d::PictureKind::Unknown;
        Video3d::DepthWorker::Model model3d = Video3d::DepthWorker::Model::Waiting;
        Clock::time_point loadingSince;
        bool loadingHinted = false;
        bool cpuHinted = false;
        int eyePairs = 0; //!< eyes' pictures made (RIFT_HOME_TEST_VIDEO3D_DUMP)
        std::vector<float> lastDepth; //!< RIFT_HOME_TEST_VIDEO3D_DUMP: the newest depth's nearness (shiftSize)
        std::vector<float> lastShift; //!< and its shift (a share of the width; below 0: in front of the window)
        QRect lastRegion; //!< and its video's box (the depth's pixels)
        QRect shiftRegion; //!< the newest depth's film box (the depth's pixels): the warp shifts nothing outside it
        uint64_t shiftId = 0; //!< the newest depth's probe (the picture it is of)
        // The warp's guide (video3d_warp.comp mode 2): each depth pixel's mean colour, for enlarging the depth along the
        // picture's own edges.
        VkBuffer guide = VK_NULL_HANDLE;
        VkDeviceMemory guideMemory = VK_NULL_HANDLE;
        VkDeviceSize guideSize = 0;
        // In the log every 10 s: its pictures kept, the pairs shown, the depths come, the model's time for them.
        int keptNow = 0;
        int pairsNow = 0;
        int ownDepthNow = 0; //!< of the pairs, those made with their picture's own depth
        int depthsNow = 0;
        double depthMsNow = 0.0;
        double modelMsNow = 0.0;
        double shiftMsNow = 0.0;
        double cpuMsNow = 0.0; //!< the depth worker's CPU time on them (both its threads)
        double shiftChangeNow = 0.0; //!< their shifts' movement from the picture before (Depth::shiftChange), summed
        double shiftChangeOverNow = 0.0;
        int shiftChangesNow = 0;
    };
    Clock::time_point video3dStatsAt = Clock::now();
    //! The frame's wait for its copies on the card (3D windows' 2D pictures shown): while a model ran on it, or not.
    struct GpuWait {
        double sum = 0.0;
        double most = 0.0;
        int frames = 0;
        int over3 = 0; //!< waits over 3 ms
        void add(double ms)
        {
            sum += ms;
            most = std::max(most, ms);
            ++frames;
            over3 += ms > 3.0 ? 1 : 0;
        }
        QString toString() const
        {
            return QStringLiteral("%1/%2 ms (%3 frames, %4 over 3 ms)")
                .arg(frames ? sum / frames : 0.0, 0, 'f', 2)
                .arg(most, 0, 'f', 1)
                .arg(frames)
                .arg(over3);
        }
    };
    GpuWait waitWithModel, waitWithoutModel;
    std::map<int, Video3dWindow> video3dWindows; //!< by window
    //! RIFT_HOME_VIDEO3D_RECORD=<folder>: each picture's way through the 3D pipeline recorded (none: off). Made with the
    //! first window in 3D (not with the compositor: a run without 3D records nothing, and the compositor made anew at
    //! shutdown does not start another recording).
    std::shared_ptr<Video3d::Recorder> video3dRecorder;
    bool video3dRecorderLooked = false;
    /*!
     * RIFT_HOME_VIDEO3D_RECORD_BURST=<pairs>: in the recording's data window, that many consecutive pairs of eyes recorded
     * from the card: the picture over a crop with a margin around it, the warp's decisions over the crop (its
     * diagnostics), both eyes over the crop at the warp's size, both eyes whole at the shown size, and the shift it
     * read. The crop: RIFT_HOME_VIDEO3D_RECORD_CROP=x,y,width,height in the warp's picture's pixels (default its middle
     * 512 x 512). Copied on the eyes' own command buffer, handed to the recording once their fence has signalled.
     */
    struct BurstPart {
        QByteArray name;
        HostBuffer buffer;
        Video3d::Recorder::GridType type = Video3d::Recorder::GridType::U8;
        int width = 0;
        int height = 0;
        int channels = 0;
    };
    struct BurstCapture {
        Video3d::StreamId stream;
        uint64_t colour = 0;
        bool complete = false; //!< every part recorded (else freed unwritten)
        std::vector<BurstPart> parts;
    };
    std::vector<BurstCapture> burstsPending;
    int burstLeft = 0;
    bool burstArmed = true;
    //! A burst's buffers the recording has written (from where they were: nothing big copied on the frame thread), to
    //! be freed by the frame thread. Shared: the recording's thread hands them back.
    struct BurstReturns {
        std::mutex mutex;
        std::vector<HostBuffer> written;
    };
    std::shared_ptr<BurstReturns> burstReturns = std::make_shared<BurstReturns>();
    //! A reset of @p w's stream (@p reason: 1 another picture size, 2 the worker made again): its next generation.
    void newVideo3dStream(int windowId, Video3dWindow &w, int reason);
    //! When each surface got its new pictures, the last 2 s (3D set up): a window's video is the surface that has the
    //! most (a browser's video over its page).
    std::map<uint64_t, std::deque<Clock::time_point>> surfacePictures;
    //! Workers ended (3D turned off): each ends on a thread of its own (TensorRT may be building its engine for a
    //! minute), collected when done, waited for when Rift Home ends.
    std::vector<std::future<void>> endingWorkers;
    void endWorker(std::unique_ptr<Video3d::DepthWorker> worker);
    // RIFT_HOME_TEST_VIDEO3D_DUMP: a 3D window's left and right pictures, once, as PNGs there (desk checks).
    HostBuffer dumpLeft;
    HostBuffer dumpRight;
    QSize dumpSize;
    bool dumpFloat = false; //!< 16-bit float values (linear, or PQ: dumpPq), else 8-bit sRGB ones
    bool dumpPq = false;
    float dumpWhite = 203.0f;
    bool dumpPending = false;
    bool dumped = false;
    std::vector<uint8_t> dumpProbe;
    QSize dumpProbeSize;
    //! RIFT_HOME_TEST_VIDEO3D_DUMP_EVERY=<seconds>: a dump every so often (the depth with it), else once.
    Clock::time_point dumpNext;
    std::vector<float> dumpDepth; //!< the depth the eyes were made with (its nearness), dumpDepthSize
    std::vector<float> dumpShift; //!< its shift
    QRect dumpRegion; //!< its video's box
    QSize dumpDepthSize;
    Clock::time_point lastFrameStart; //!< RIFT_HOME_LOG_FRAME_GAPS
    //! A buffer the CPU sees, mapped; @p readBack: the CPU reads it (readBackMemoryType), else writes it for the card.
    bool createHostBuffer(VkDeviceSize size, HostBuffer &buffer, bool readBack = false);
    //! A storage buffer in the card's own memory (cleared with vkCmdFillBuffer: transfer destination too).
    bool createDeviceBuffer(VkDeviceSize size, VkBuffer &buffer, VkDeviceMemory &memory);
    void freeHostBuffer(HostBuffer &buffer);
    //! At a frame's start: the windows with 3D on (their workers, made or ended), the workers' newest shifts into their
    //! buffers, what the pictures are (a 3D film's halves to the windows), the hints.
    void updateVideo3d(LayerBridge &bridge, const LayerBridge::Frame &taken);
    //! After recordShow for a surface: a 3D window's probe, and its right eye's picture (into @p acquired's swapchains).
    //! @p buffer: the buffer just copied; none: the same picture shown again at another level (refiltered).
    void recordVideo3d(uint64_t surfaceId, SurfaceLayer &layer, const BufferHandoff *buffer, std::vector<XrSwapchain> &acquired);
    //! After the frame's copies: the probes to the workers.
    void readVideo3dProbes();
    //! A video's picture: HDR, YUV, or 10-bit or float (a browser's page and controls are 8-bit RGB, and can repaint as
    //! often as its video plays).
    bool videoLayer(uint64_t id) const
    {
        const auto layer = layers.find(id);
        if (layer == layers.end()) {
            return false;
        }
        const SurfaceLayer &l = layer->second;
        return l.hdr.transfer != Color::LayerTransfer::Sdr || l.storage == VK_FORMAT_R16G16B16A16_SFLOAT || l.drmFormat == DRM_FORMAT_NV12
            || l.drmFormat == DRM_FORMAT_P010;
    }
    uint64_t video3dFrame = 0; //!< frames counted (a kept picture's eyes come a frame after it)
    //! A window's eyes' pictures and kept pictures freed (its swapchains to the spares).
    void freeEyes(Video3dWindow &w);
    //! Both eyes' pictures from the kept picture its new depth is of (this frame's copies), each half the shift one way.
    bool recordEyes(Video3dWindow &w, const SurfaceLayer &layer, const KeptPicture &kept, std::vector<XrSwapchain> &acquired);
    //! The 3D window showing @p layer as 2D made 3D now (its right eye's picture made), or null.
    const Video3dWindow *convertedWindow(int windowId) const;
    uint32_t eyeWidth = 0; //!< the runtime's recommended view width: its 1:1 size at the lens centre
    float sharpDensity = 0.0f; //!< pixels a radian a window may show before it gets a filtered copy; 0: not yet/off
    bool sharpOff = false; //!< RIFT_HOME_SHARP=0 (before/after checks)
    float sharpFactor = Spatial::Sharpness::kDensityFactor; //!< RIFT_HOME_SHARP_FACTOR

    std::set<int64_t> swapchainFormats;
    std::map<uint64_t, SurfaceLayer> layers;
    /*!
     * A surface gone from its window (destroyed, or no longer shown in it) whose picture stays until the window's
     * surfaces all have theirs: an app replaces a surface with a new one at once (Firefox its page's and its video's,
     * every 2 to 3 s while an SDR video plays), and the new one's first picture can wait a frame or two for its
     * import. Without it the window showed shards of itself for that long.
     */
    struct Lingering {
        int windowId = 0;
        SurfacePlacement placement;
        size_t order = 0; //!< its place among the window's surfaces (their stacking)
        Clock::time_point since;
        bool destroyed = false; //!< its layer goes when it stops lingering
        int frames = 0;
    };
    std::map<uint64_t, Lingering> lingering;
    //! Each window's picture sent the last frame (its surfaces' area): a frame sending much less is a hole (logged).
    struct WindowSent {
        int64_t area = 0;
        int width = 0;
        int height = 0;
        int lowFrames = 0;
    };
    std::unordered_map<int, WindowSent> windowSent;
    int windowHolesTold = 0;
    std::map<int, std::vector<SurfacePlacement>> lastWindowSurfaces; //!< by window: its surfaces the last frame
    void holdReplacedSurfaces(LayerBridge &bridge, LayerBridge::Frame &taken);
    //! @p buffer's picture can be copied now: the client's GPU work on it done, its memory imported (or never to be shown).
    bool bufferReady(const BufferHandoff &buffer);
    //! Windows whose pictures wait for each other (holdReplacedSurfaces): since when, how many frames.
    std::unordered_map<int, std::pair<Clock::time_point, int>> windowHeld;
    //! Surfaces shown without a picture (none came yet, or none can be shown): since when (a window waits for them a
    //! little only).
    std::unordered_map<uint64_t, Clock::time_point> pictureless;
    //! This frame: the surfaces of windows that have new ones (their new swapchains made together, not one a frame).
    std::unordered_set<uint64_t> changingWindowSurfaces;
    std::set<uint64_t> warned;
    std::unordered_map<std::string, ImportedBuffer> importCache; //!< by importKey (the memory, not the client's buffer)
    static constexpr double kImportBudgetMs = 2.0; //!< without the Importer: new imports a frame, past this the rest wait
    std::shared_ptr<Importer> importer; //!< made with the device (init), gone before it (shutdown)
    //! Buffers whose import failed, and when: not shown, asked again after kImportRetry (a passing shortage).
    std::unordered_map<std::string, Clock::time_point> failedImports; //!< by importKey
    static constexpr size_t kFailedImportsKept = 256;
    static constexpr std::chrono::seconds kImportRetry{2};
    /*!
     * Swapchains of layers just gone (or resized), kept a moment for new layers: Firefox makes a new video surface at
     * every seek, new video and fullscreen switch, and destroying a swapchain and making another cost 5-10 ms each
     * (late frames). And RiftLinux's client library keeps memory for each swapchain made (its command pool,
     * never trimmed: about 100 KB each): windows opening
     * and closing made a dozen each time. At most kSpareSwapchains or kSpareMegabytes; small ones (a window frame's art)
     * kept kSmallSpareKept, big ones (video) kSpareKept; destroyed one a frame.
     */
    struct SpareSwapchain {
        XrSwapchain swapchain = XR_NULL_HANDLE;
        std::vector<VkImage> images;
        VkFormat format = VK_FORMAT_UNDEFINED;
        int width = 0;
        int height = 0;
        Clock::time_point since;
        double megabytes() const
        {
            return (format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8.0 : 4.0) * width * height * double(images.size()) / 1e6;
        }
        std::chrono::seconds kept() const
        {
            return megabytes() < kSmallSpareMegabytes ? kSmallSpareKept : kSpareKept;
        }
    };
    std::vector<SpareSwapchain> spareSwapchains; //!< oldest first
    static constexpr size_t kSpareSwapchains = 24;
    static constexpr double kSpareMegabytes = 768.0;
    /*!
     * A layer's own images kept a while after it went (destroyLayer): its pass image, and the picture of a shared-memory
     * one (Rift Home's art, a CPU-drawn app). A new layer of that kind, format and size (a pass image up to 2.25 times the
     * area, when the whole picture is shown) takes them instead of allocating on the frame thread: a window opened again
     * spent 6-9 ms a frame on its images.
     */
    struct SpareImage {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        bool pass = false; //!< a pass image (else a shared-memory picture)
        VkFormat format = VK_FORMAT_UNDEFINED;
        int width = 0;
        int height = 0;
        Clock::time_point since;
        double megabytes() const
        {
            return (format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8.0 : 4.0) * width * height / 1e6;
        }
    };
    std::vector<SpareImage> spareImages; //!< oldest first
    static constexpr std::chrono::seconds kSpareImagesKept{60};
    static constexpr double kSpareImageMegabytes = 400.0;
    int imagesReused = 0; //!< taken from spareImages in the last 10 s
    //! A spare image as described above into @p image, @p memory (its size in @p width, @p height); false: none fits.
    bool takeSpareImage(bool pass, VkFormat format, int &width, int &height, bool larger, VkImage &image, VkDeviceMemory &memory)
    {
        auto best = spareImages.end();
        for (auto it = spareImages.begin(); it != spareImages.end(); ++it) {
            const bool fits = it->pass == pass && it->format == format
                && ((it->width == width && it->height == height)
                    || (larger && it->width >= width && it->height >= height && double(it->width) * it->height <= 2.25 * double(width) * height));
            if (fits && (best == spareImages.end() || double(it->width) * it->height < double(best->width) * best->height)) {
                best = it;
            }
        }
        if (best == spareImages.end()) {
            return false;
        }
        image = best->image;
        memory = best->memory;
        width = best->width;
        height = best->height;
        spareImages.erase(best);
        ++imagesReused;
        return true;
    }
    void spareImage(bool pass, VkFormat format, int width, int height, VkImage image, VkDeviceMemory memory)
    {
        if (image != VK_NULL_HANDLE && memory != VK_NULL_HANDLE && width > 0 && height > 0) {
            spareImages.push_back({image, memory, pass, format, width, height, Clock::now()});
        } else {
            freeImageLater(image, memory);
        }
    }
    static constexpr std::chrono::seconds kSpareKept{60};
    static constexpr double kSmallSpareMegabytes = 32.0;
    static constexpr std::chrono::seconds kSmallSpareKept{600};
    int swapchainsReused = 0; //!< in the stats period
    //! @p layer's swapchain to the spares (none left on the layer).
    void spareSwapchain(SurfaceLayer &layer);
    //! At a frame's start: one spare past its time or the limits destroyed (each costs the runtime a few ms).
    void pruneSpareSwapchains(bool all);
    //! How long an unused import is kept (RIFT_HOME_IMPORT_KEEP_MS: a test's setting).
    std::chrono::milliseconds importKeptUnused{qEnvironmentVariableIsSet("RIFT_HOME_IMPORT_KEEP_MS")
                                                         ? qEnvironmentVariableIntValue("RIFT_HOME_IMPORT_KEEP_MS")
                                                         : 3000};
    static constexpr size_t kImportsKept = 128; //!< windows' buffers (2-4 each) and videos' frame pools (Firefox: about 11)

    // Windows in the room and the controllers.
    Options options;
    Spatial::SpatialLayout layout;
    XrInput input;
    bool inputReady = false;
    bool focused = false;
    std::optional<Clock::time_point> firstFocusAt; //!< new windows open in front of the user from a while after this
    XrTime lastDisplayTime = 0;
    //! The head in the arrangement's space (what the layout, the dock and Home work with): roomHead through the recline.
    Spatial::Pose head;
    Spatial::Pose roomHead; //!< the head in the room (LOCAL)
    // Recline (Spatial/Recline.hpp): the arrangement turned to where the user looks. recline maps the layout into the
    // room; what is shown goes out through it, the head and the rays come in through its inverse.
    Spatial::Pose recline;
    Spatial::Pose reclineFrom; //!< where the turn started
    Spatial::Pose reclineTarget;
    float reclineProgress = 1.0f; //!< of the turn, 0..1 over Spatial::kReclineSeconds
    bool reclined = false;
    struct HandState {
        bool trigger = false;
        bool squeeze = false;
        bool primary = false;
        bool stickClick = false;
        bool scrolling = false;
        bool rightClick = false; //!< the right button is down (a button given it: by default A, the thumbstick presses)
        bool middleClick = false; //!< the middle button is down (a button given it)
        Clock::time_point lastDeflect; //!< the thumbstick was last pushed (scrolling): its click is no right click then
        int hoverWindow = 0;
        // Where the ray was when the finger started pulling the trigger: pulling tips the controller down a little
        // before the click registers (YouTube's fullscreen button was pressed as its neighbour).
        float lastTrigger = 0.0f;
        struct Armed {
            int windowId;
            double x;
            double y;
            Spatial::Vec3 direction;
            Clock::time_point at;
        };
        std::optional<Armed> armed;
    };
    HandState handState[2];
    int activeHand = 1;
    int grabHand = -1;
    int pointerWindow = 0; //!< the window that has the Wayland pointer
    int pressedWindow = 0; //!< the window a click started on: it keeps the pointer until release
    double lastX = -1.0;
    double lastY = -1.0;
    XrInput::Hand hands[2];
    //! The controllers in the room (Rift Home's own models): a projection layer of Rift Home's own, one
    //! swapchain an eye, 16-bit float with an HDR description (linear light: highlights past white).
    struct ControllerLayer {
        XrSwapchain swapchains[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
        std::array<std::vector<VkImage>, 2> images;
        uint32_t width = 0;
        uint32_t height = 0;
        bool hdr = false;
        ControllerRenderer renderer;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool submitted = false; //!< its fence is waited for before the next frame records again (never in this frame)
    };
    std::shared_ptr<ControllerLayer> controllerLayer;
    //! A room package's 3D scene: a projection layer of Rift Home's own, one 8-bit sRGB swapchain an eye, under the
    //! windows and over the sky (infinitely far, its equirect layer).
    struct SceneLayer {
        XrSwapchain swapchains[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
        std::array<std::vector<VkImage>, 2> images;
        uint32_t width = 0;
        uint32_t height = 0;
        SceneRenderer renderer;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool submitted = false;
    };
    std::shared_ptr<SceneLayer> sceneLayer;
    std::shared_ptr<Room::PreparedRoom> roomScene; //!< the room's scene now (null: a picture): its layer, its rules for windows
    std::shared_ptr<Room::PreparedRoom> pendingRoomScene; //!< the next room's, with its picture
    bool roomSceneChanged = false;
    Clock::time_point roomSceneStart; //!< its animations' start
    // A room that is a live picture ("live:<name>", experimental): its source, the real head over the last second (a
    // picture is placed where the head looked when it was taken, never fixed to the view), where the newest one shows.
    std::unique_ptr<LiveRoomSource> liveRoom;
    Spatial::PoseHistory liveHeads{std::chrono::seconds(25)}; //!< long enough to measure its frames' age over 20 s
    std::optional<Spatial::LiveQuad> liveQuad;
    //! A rolling shutter's picture: how the camera turned while its rows were read, top to bottom (camera axes: x right,
    //! y down, z forward), for its GPU copy to take each row back (its lens pass).
    std::array<float, 3> liveRowsTurn{};
    bool liveOnHeadset = true; //!< its camera moves with the head (its newest picture says)
    /*!
     * What is measured of a camera on the headset from its pictures' motion and the head's turns (Spatial::
     * calibrateLiveView): how old its frames arrive and its lens' angle, per kind and mode (the picture's calibration
     * key), kept in the state folder (live-room-calibration.json) and refined while it is shown. Measured on its own
     * thread every 2 s from the last 20 s of motion.
     */
    struct LiveMeasure {
        float delayMs = 0.0f;
        float fovDegrees = 0.0f;
        float fit = 0.0f;
        int samples = 0;
        QDateTime when; //!< when it was settled
    };
    /*!
     * A camera's lens does not change: once five good measures agree (lens within 4 degrees, timing within 20 ms) their
     * median is settled, used from then on (until then the source's own values) and kept for the next start; measuring
     * stops. A hand or a controller moving in front of the camera (pressing a menu button) moved the measures a few
     * degrees each time, and the picture with them. Settings' Measure again starts over (liveRoom.measureAgain).
     */
    QJsonValue liveMeasureAgain{QJsonValue::Undefined};
    std::map<QString, LiveMeasure> liveMeasured;
    std::deque<LiveMeasure> liveRecent; //!< the last good single measures of the camera being measured (their median is used)
    std::vector<Spatial::MotionSample> liveMotion;
    QString liveMotionKey;
    int liveMotionWidth = 0;
    bool liveMotionCaptured = false; //!< its frames' moments are when they were taken (stamped): their age is about 0
    std::optional<float> liveLens; //!< its lens' own angle, where known (LiveRoomPicture::lensKnown): only its timing measured
    std::future<std::optional<Spatial::LiveCalibration>> liveMeasuring;
    QString liveMeasuringKey;
    Clock::time_point liveMeasuredAt;
    Clock::time_point liveMeasureSaved;
    bool liveMeasureDirty = false;
    bool liveMeasureSaid = false;
    void measureLiveRoom();
    QString liveMeasuresFile() const;
    void loadLiveMeasures();
    void saveLiveMeasures();
    /*!
     * Around the picture: the picture stretched along a curve until it covers the lenses, and the
     * rest of the room a soft glow of its colours (as a photo room's), so nothing around is black. Made on its own thread
     * from the newest picture at most 15 times a second, shown where that picture was taken.
     */
    struct LiveSurround {
        std::future<QImage> image;
        Spatial::Pose camera; //!< where the picture it is made from looked (turned as it is shown)
    };
    std::optional<LiveSurround> liveSurrounding;
    Clock::time_point liveSurroundStarted;
    std::optional<Spatial::Pose> liveSurroundPose; //!< the surround shown now
    bool liveGlow = false; //!< the live view's glow around its picture (liveRoom.viewAround "glow"), else black
    std::optional<Spatial::Vec3> liveCameraOffsetUsed; //!< the camera's place on the headset in use (logged as it changes)
    //! The live view's newest picture: the camera when it was taken (the head's orientation times its place on the
    //! headset), and its place on the headset.
    std::optional<Spatial::Quat> liveCaptureCamera;
    Spatial::Quat liveMount{0.0f, 0.0f, 0.0f, 1.0f};
    Spatial::Quat liveViewFacing{0.0f, 0.0f, 0.0f, 1.0f}; //!< the desk view's: its turn from the head (where it looks, level)
    Spatial::Quat liveViewLevel{0.0f, 0.0f, 0.0f, 1.0f}; //!< the live view's frame in the room: where the head looked, level
    Spatial::Vec3 liveCapturePosition; //!< where the camera was when its newest picture was taken (the room, LOCAL)
    float liveDistance = 2.5f; //!< the newest picture's distance: the surround's
    std::optional<std::array<float, 4>> liveMountUsed; //!< the camera's measured place on the headset in use (logged as it changes)
    bool liveMountCalibrated = false; //!< a calibrated mount (liveRoom.mount) in use (logged as it changes)
    float liveSharpen = 0.0f; //!< the newest picture's sharpening
    std::optional<LiveRoomLens> liveLensRemap; //!< the newest picture's lens: made a pinhole's on the GPU
    bool liveMeasuringWanted = true; //!< the source told to measure its frames' motion (it starts so)
    Clock::time_point livePictureAt; //!< when its newest picture came
    bool livePictureStale = false; //!< none came for a second: hidden (a frozen picture would hang in the room)
    /*!
     * RIFT_HOME_LIVE_RECORD=<folder>: the head poses as tracked (heads.csv) and where each picture was placed
     * (placed.csv), steady_clock nanoseconds, beside what the source records there: to check offline that frames land
     * where their content says.
     */
    std::unique_ptr<QFile> liveHeadsRecord;
    std::unique_ptr<QFile> livePlacedRecord;
    //! The live room at options.environment shown (its source started), or the one before stopped.
    void startLiveRoom();
    void stopLiveRoom();
    //! The live view on or off: the camera's view of the room, full screen, everything else faded out (windows, Home, the
    //! dock, the room); its source started for it and stopped after.
    void setLiveView(LayerBridge &bridge, bool on);
    bool liveView = false;
    float liveViewFade = 0.0f; //!< the rest fading out under it (1: hidden)
    QString liveViewSource; //!< the live source it shows: the first this build has (none: no live view)
    std::optional<Clock::time_point> liveViewStarting; //!< waiting for its first picture since
    Room::SceneState roomSceneState;
    void createSceneLayer();
    void destroySceneLayer();
    /*!
     * How far the room's scene is lowered: RIFT_HOME_ROOM_EYE_HEIGHT (metres from its floor to the eyes) tries a room
     * from higher above its ground or water than it was made for (or lower); 0 as made.
     */
    float roomSceneDrop() const
    {
        static const float wanted = qEnvironmentVariable("RIFT_HOME_ROOM_EYE_HEIGHT").toFloat();
        return roomScene && wanted > 0.0f ? wanted - roomScene->manifest.eyeHeight : 0.0f;
    }
    QString controllerState; //!< logged when it changes: how many are drawn, or why none
    bool testControllers = false; //!< RIFT_HOME_TEST_CONTROLLERS=1: both shown in front of the view (desk checks)
    void createControllerLayer();
    void destroyControllerLayer();
    std::optional<Spatial::Hit> hits[2];
    Spatial::RayFilter rayFilters[2]; //!< hand tremor out of the rays
    Spatial::ClickLock clickLock; //!< a click stays where it was pressed
    //! The last press, for double clicks: a second press soon after and close by goes where the first went (up to
    //! 50 px apart: Dolphin saw two clicks on a folder and renamed it instead of opening it).
    struct LastPress {
        int windowId = 0;
        double x = 0.0;
        double y = 0.0;
        Spatial::Vec3 direction;
        Clock::time_point at;
    };
    std::optional<LastPress> lastPress;
    /*!
     * Apps tell a double click by the events' times (Qt and GTK: 400 ms unless set otherwise; trigger pulls can come
     * 500-850 ms apart, and with the user's own app settings Rift Home's 800 ms do not apply): a snapped second
     * press is stamped at most 250 ms after the first, and every later event as much earlier (pointer times only ever
     * lag).
     */
    uint32_t clickTimeShiftMs = 0;
    uint32_t lastPressMs = 0; //!< the last press's time as sent (shifted)
    uint32_t lastReleaseMs = 0;
    bool grabByTrigger = false; //!< the grab started on the grab bar (ends with the trigger, not the grip)
    // The window frame: per window, its controls this frame, whether it shows, what its art shows.
    struct Chrome {
        Spatial::FrameLayout frame;
        Spatial::Pose surface; //!< the window's plane
        Clock::time_point lastNear{};
        bool visible = false;
        Spatial::FrameControl hovered = Spatial::FrameControl::None;
        std::optional<FrameArt::Menu> menuArt;
        QString labelArt;
        std::optional<FrameArt::Strip> topArt, sideArt, bottomArt; //!< the strips as painted last
        Spatial::FrameRect topStrip, sideStrip, bottomStrip; //!< their places (window-local metres)
        uint64_t mainSurface = 0; //!< its largest surface (a player's video): what its numbers describe
        QStringList statsArt;
        std::optional<std::tuple<int, int, int, int, QString>> aspectArt; //!< (lit, colours lit, hovered, pressed, Original's ratio)
    };
    std::map<int, Chrome> chrome;
    //! The resize button pointed at or dragged: the window's numbers show above it.
    bool statsShown(int windowId, const Chrome &c) const
    {
        return c.hovered == Spatial::FrameControl::Resize
            || (chromeDrag && chromeDrag->windowId == windowId && chromeDrag->control == Spatial::FrameControl::Resize);
    }
    //! A window's numbers: its pixels (those asked while resizing) and shape; its picture's colour and depth, and the
    //! pixels the headset gets of it (the filtered copy Spatial::Sharpness makes, or all of them).
    QStringList statsFor(int windowId, const Chrome &c) const;
    struct ChromeHit {
        int windowId = 0;
        Spatial::FrameControl control = Spatial::FrameControl::None;
        float distance = 0.0f;
        Spatial::Vec3 point;
        float localX = 0.0f; //!< window-local metres along its surface (Spatial::Hit's)
        float localY = 0.0f;
    };
    std::optional<ChromeHit> chromeHits[2]; //!< the ray on a control (or on the plane of the one it drags)
    std::optional<ChromeHit> chromeUnder[2]; //!< the control really under the ray (a menu button acts on release there)
    struct ChromeDrag {
        int hand;
        int windowId;
        Spatial::FrameControl control;
    };
    std::optional<ChromeDrag> chromeDrag;
    //! The resize handle held: the size last asked of the app, and when.
    struct ResizeDrag {
        int width = 0; //!< the size last asked
        int height = 0;
        Clock::time_point sent{};
        int startWidth = 0; //!< the window's size when the handle was taken
        int startHeight = 0;
        float startX = 0.0f; //!< where the ray was on it then (window-local metres)
        float startY = 0.0f;
        bool moved = false; //!< asked anything yet (grabbing alone changes nothing)
        int pendingWidth = 0; //!< the latest size the ray asks for (sent at most every 120 ms; on release if newer)
        int pendingHeight = 0;
    };
    std::optional<ResizeDrag> resizeDrag;
    /*!
     * The size the resize handle asks for: the window's size when taken, grown by how far the ray has moved since, twice
     * (it grows about its centre). Session m3-desk-1: from the ray's place alone the first request jumped (the handle
     * sits outside the window's corner).
     */
    std::pair<int, int> resizeTarget(int windowId, const ChromeHit &onPlane) const
    {
        const auto placed = layout.windows().find(windowId);
        if (!resizeDrag || placed == layout.windows().end() || placed->second.scale <= 0.0f) {
            return {0, 0};
        }
        const float perMetre = layout.pixelsPerMeter() / placed->second.scale;
        const float dx = std::fabs(onPlane.localX) - std::fabs(resizeDrag->startX);
        const float dy = std::fabs(onPlane.localY) - std::fabs(resizeDrag->startY);
        // Within a quarter and four times the size it had (a ray far off the window once asked 92757 px), at most 4K a
        // side; the cinema screen up to 8K (Window::kMaxScreenWidth: supersampling).
        const bool cinema = windowId == layout.cinemaWindow();
        const auto within = [](float value, int start, float largest) {
            return int(std::lround(std::clamp(value, std::max(320.0f, start * 0.25f), std::min(largest, start * 4.0f))));
        };
        // (A window shown larger for its 3D film: its pixels that much fewer a metre.)
        return {within(resizeDrag->startWidth + 2.0f * dx * perMetre / placed->second.stretchX, resizeDrag->startWidth, cinema ? 7680.0f : 3840.0f),
                within(resizeDrag->startHeight + 2.0f * dy * perMetre / placed->second.stretchY, resizeDrag->startHeight, cinema ? 4320.0f : 3840.0f)};
    }
    Spatial::FrameControl hapticControl[2] = {Spatial::FrameControl::None, Spatial::FrameControl::None};
    //! The resize button acts on a window that is not fullscreen, and on the cinema screen (not an X11 app's: its
    //! fullscreen is the X screen's size).
    bool resizable(const Spatial::SpatialWindow &window) const
    {
        return !window.fullscreen || (window.windowId == layout.cinemaWindow() && !window.x11);
    }
    //! Asks the app for a new size (window pixels), noted in the layout: a cinema screen keeps its scale for it.
    void askResize(LayerBridge &bridge, int windowId, int width, int height)
    {
        PointerEvent e;
        e.type = PointerEvent::Type::Resize;
        e.windowId = windowId;
        e.x = width;
        e.y = height;
        bridge.sendInput(e);
        layout.askedSize(windowId, width, height);
    }
    /*!
     * A shape for the cinema screen (its row): pixels as large as fit a UHD picture (a 4K film's own), the screen in the
     * 16:9 frame around the one it was (Spatial::shapeWidthInFrame: back and forth, the same size); Original: the size the app gave its
     * window (a player opens at its video's shape, a game at its own).
     */
    /*!
     * The cinema screen's row of shapes is for mpv only: it opens its window at its video's shape (Original is the
     * film's); another app's window shape is not its video's (a browser, Stremio, a game), and the resize button
     * serves those. Not an X11 app (its fullscreen is the X screen's).
     */
    static bool shapesFor(const Spatial::SpatialWindow &window)
    {
        return !window.x11 && window.appId == "mpv";
    }
    void cinemaShape(LayerBridge &bridge, int hand, int windowId, int index, bool quiet = false)
    {
        const auto placed = layout.windows().find(windowId);
        if (placed == layout.windows().end() || windowId != layout.cinemaWindow() || !shapesFor(placed->second) || index < 0) {
            return;
        }
        const Spatial::SpatialWindow &window = placed->second;
        float aspect = Spatial::kAspectValues[index];
        if (index == 0) {
            if (window.naturalWidthPx <= 0 || window.naturalHeightPx <= 0) {
                if (!quiet) {
                    showHint(QStringLiteral("The film's own shape is not known"), QStringLiteral("Choose one of the other shapes."), 3);
                }
                return;
            }
            aspect = float(window.naturalWidthPx) / float(window.naturalHeightPx);
        }
        const auto [width, height] = Spatial::screenPixels(aspect);
        const float metres = Spatial::shapeWidthInFrame(aspect, layout.widthMeters(window), layout.heightMeters(window));
        layout.setCinemaShape(windowId, width, height, metres);
        askResize(bridge, windowId, width, height);
        if (!quiet) {
            input.haptic(hand, 0.5f, 20'000'000);
        }
        qCInfo(lcXr).noquote() << QStringLiteral("frame: cinema screen of window %1 shaped %2 (%3:1): %4x%5 pixels, %6 m wide")
                                      .arg(windowId)
                                      .arg(QLatin1String(controlName(Spatial::kAspectOrder[index])))
                                      .arg(aspect, 0, 'f', 3)
                                      .arg(width)
                                      .arg(height)
                                      .arg(metres, 0, 'f', 2);
    }
    //! A grab of a window whose place is locked: says so (at most once a minute a window: a grip pressed by chance
    //! during a film puts no text over it each time).
    std::map<int, Clock::time_point> lockedHintAt;
    void grabbedLocked(int windowId)
    {
        const auto placed = layout.windows().find(windowId);
        if (placed == layout.windows().end() || !placed->second.locked) {
            return;
        }
        qCInfo(lcXr) << "window" << windowId << "is locked in place: the grab only scales it";
        const auto now = Clock::now();
        const auto last = lockedHintAt.find(windowId);
        if (last == lockedHintAt.end() || now - last->second > std::chrono::minutes(1)) {
            lockedHintAt[windowId] = now;
            showHint(QStringLiteral("This window is locked in place"), QStringLiteral("Unlock it with the padlock above it."), 2);
        }
    }
    std::map<int, std::pair<bool, bool>> sizeStates; //!< window: (fullscreen, maximized)
    std::map<uint64_t, std::unique_ptr<BufferHandoff>> pendingArt; //!< uploaded at the next frame's copies
    /*!
     * Home's art painted away from the frame (Home's grid, the keyboard or a menu painted in the frame
     * took up to 49 ms, and frames dropped): FrameArt runs on one worker only, with copies of what it draws; done art is
     * uploaded from the next frame on, and a newer request for a layer wins over an older one still being painted.
     */
    struct ArtPainter {
        ArtPainter()
        {
            pool.setMaxThreadCount(1);
            pool.setObjectName(QStringLiteral("rh-art")); // (its thread's name: top and nvtop show it)
        }
        std::mutex mutex;
        std::map<uint64_t, uint64_t> latest; //!< layer: its newest request still being painted (none once done)
        std::map<uint64_t, QImage> done;
        uint64_t requests = 0;
        QThreadPool pool; //!< last: destroyed first, waiting for the work still running
    };
    std::unique_ptr<ArtPainter> artPainter = std::make_unique<ArtPainter>();
    //! Screenshots are drawn here, off the frame thread; shutdown waits for one still being drawn (it maps the read-backs'
    //! memory and hands their freeing back to this compositor).
    std::unique_ptr<QThreadPool> screenshotPool = [] {
        auto pool = std::make_unique<QThreadPool>();
        pool->setObjectName(QStringLiteral("rh-shot")); // (its threads' name)
        return pool;
    }();
    //! A screenshot just written, for the frame loop to say so (set on the screenshot pool).
    struct SavedShot {
        std::mutex mutex;
        QString path;
    };
    std::unique_ptr<SavedShot> savedShot = std::make_unique<SavedShot>();
    //! A screenshot written (any thread): the frame loop shows "Screenshot saved".
    void screenshotSaved(const QString &path);
    template<typename... Params, typename... Args>
    void paintArt(uint64_t layer, QImage (*paint)(Params...), Args &&...args)
    {
        ArtPainter *painter = artPainter.get();
        uint64_t request = 0;
        {
            std::lock_guard lock(painter->mutex);
            request = ++painter->requests;
            painter->latest[layer] = request;
        }
        painter->pool.start([painter, layer, request, paint, copies = std::make_tuple(std::decay_t<Args>(std::forward<Args>(args))...)] {
            QImage image = std::apply(paint, copies);
            std::lock_guard lock(painter->mutex);
            // Only the newest request of a layer still wanted is shown (a newer one, or the layer gone, drops this).
            if (const auto newest = painter->latest.find(layer); newest != painter->latest.end() && newest->second == request) {
                painter->done[layer] = std::move(image);
                painter->latest.erase(newest);
            }
        });
    }
    //! A layer gone: its art still being painted is never shown.
    void cancelArt(uint64_t layer)
    {
        std::lock_guard lock(artPainter->mutex);
        artPainter->latest.erase(layer);
        artPainter->done.erase(layer);
    }
    //! The art painted since the last frame, to the copies.
    void takePaintedArt()
    {
        std::map<uint64_t, QImage> done;
        {
            std::lock_guard lock(artPainter->mutex);
            done.swap(artPainter->done);
        }
        for (auto &[layer, image] : done) {
            pendingArt[layer] = imageBuffer(image);
        }
    }
    std::vector<Spatial::Pose> headHistory; //!< the last half second of head poses (a recentre's jump is in there)
    int recentreFrames = -1; //!< frames until the pending recentre is worked out (-1: none pending)
    // The virtual keyboard: in the room below the gaze while open; either hand types on it.
    Spatial::VirtualKeyboard keyboard;
    bool keyboardOpen = false;
    bool keyboardAuto = false; //!< opened because a text field was focused: closes when it is left
    bool keyboardWanted = false; //!< last frame, the window last clicked had a text field focused
    //! When its text field was left: the keyboard closes a moment later unless a field is focused again (clicks
    //! in Dolphin focused and left a field several times a second, the keyboard flashed open and shut).
    std::optional<Clock::time_point> textFieldLeftAt;
    int lastClickedWindow = 0; //!< by the user: a text field focused there (not by an app starting) opens the keyboard
    Spatial::Pose keyboardPose;
    struct KeyHit {
        int key = -1; //!< -1: on the keyboard, between keys
        float distance = 0.0f;
        Spatial::Vec3 point;
        bool bar = false; //!< on its grab bar
    };
    // Moving the keyboard (its grab bar with the trigger, or the grip anywhere on it); where it opens, relative to
    // the gaze, follows where the user left it.
    struct KeyboardGrab {
        int hand;
        bool byGrip;
        float distance;
        Spatial::Vec3 offsetLocal; //!< from the grabbed point to the keyboard's centre, keyboard-local
    };
    std::optional<KeyboardGrab> keyboardGrab;
    float keyboardAzimuth = 0.0f; //!< from the gaze, radians
    float keyboardDistance = 0.62f; //!< horizontal, metres
    float keyboardHeight = -0.42f; //!< below the eyes
    std::optional<int> keyboardBarArt; //!< its state as drawn
    std::optional<KeyHit> keyHits[2];
    int keyHeld[2] = {-1, -1};
    std::optional<std::array<bool, 4>> keyboardArt; //!< shift, caps lock, ctrl, alt as drawn
    int keysTyped = 0; //!< counted, never logged one by one (passwords)
    // The launcher (left menu button): a page of apps in front of the user.
    bool launcherOpen = false;
    Spatial::Pose launcherPose;
    int launcherPage = 0;
    int launcherArtPage = -1; //!< the page its image shows (-1: none yet)
    struct CellHit {
        int cell = -1; //!< on the page; -1: on the panel, not on an app
        float distance = 0.0f;
        Spatial::Vec3 point;
        int card = -1; //!< a running app's card (index in running)
        bool close = false; //!< on that card's close button
        bool search = false; //!< on the search field
    };
    // Home's search: the virtual keyboard types into it; the apps shown are those matching.
    QString homeQuery;
    bool homeSearching = false;
    bool keyboardForSearch = false; //!< the keyboard was opened for the search (closes with it)
    //! The apps Home shows (indices in options.apps): all, or those whose name holds the query.
    std::vector<int> homeApps() const
    {
        std::vector<int> shown;
        for (size_t i = 0; i < options.apps.size(); ++i) {
            if (homeQuery.isEmpty() || options.apps[i].name.contains(homeQuery, Qt::CaseInsensitive)) {
                shown.push_back(int(i));
            }
        }
        return shown;
    }
    //! A key typed into Home's search (the keyboard's events go there instead of to a window).
    void typeIntoSearch(LayerBridge &bridge, int key, bool upper);
    //! The open windows, for Home's running apps, in the order they opened.
    struct RunningWindow {
        int windowId = 0;
        QString title;
        std::string appId;
        bool minimized = false;
        uint32_t vrApp = 0; //!< another VR app (the runtime's client id), not a window
        bool vr = false;
    };
    std::vector<RunningWindow> runningWindows;
    std::map<int, int> minimizeSeen; //!< per window: its app's minimize requests handled so far
    QString launcherArtRunning; //!< the running apps as Home's image shows them
    int cardPressed[2] = {-1, -1};
    bool cardClosePressed[2] = {false, false};
    //! An app's icon for its window (by app id), or none.
    QImage iconForApp(const std::string &appId) const
    {
        const QString id = QString::fromStdString(appId).toLower();
        for (const auto &app : options.apps) {
            const QString candidate = app.id.toLower();
            if (!id.isEmpty() && (candidate == id || candidate.endsWith(QLatin1Char('.') + id))) {
                return app.icon;
            }
        }
        return {};
    }
    std::optional<CellHit> cellHits[2];
    int homeFramesOnHome = 0; //!< while home is open: frames a ray was on it, and on an app
    int homeFramesOnApp = 0;
    int homeFrames = 0;
    int cellPressed[2] = {-1, -1};
    bool lastMenu = false; //!< the menu button last frame (its presses are logged)
    Clock::time_point menuPressedAt{};
    Clock::time_point lastToggle{}; //!< home and dock toggles: one a press, not two (a press seen twice)
    float lastStickX[2] = {0.0f, 0.0f};
    // The dock (X button): Home, keyboard, Follow all, time, volume.
    bool dockOpen = false;
    Spatial::Pose dockPose;
    struct DockHit {
        Spatial::DockItem item = Spatial::DockItem::None;
        float distance = 0.0f;
        Spatial::Vec3 point;
        bool bar = false; //!< on its grab bar
    };
    // Moving the dock (it sat in the middle of the view; a grab lets it sit lower or
    // higher): its grab bar with the trigger or the grip anywhere on it, as the keyboard; it opens where it was left,
    // relative to the gaze (kept with the window placements).
    struct DockGrab {
        int hand;
        bool byGrip;
        float distance;
        Spatial::Vec3 offsetLocal; //!< from the grabbed point to the dock's centre, dock-local
    };
    std::optional<DockGrab> dockGrab;
    float dockAzimuth = 0.0f; //!< from the gaze, radians
    float dockDistance = 0.76f; //!< horizontal, metres
    float dockHeight = -0.38f; //!< below the eyes (was 0.30, too high)
    Spatial::Pose dockOpenedHead; //!< the head in the room when the dock opened: where the dock's Recline turns to
    std::optional<int> dockBarArt;
    void beginDockGrab(int hand, bool byGrip, const DockHit &hit);
    void updateDockGrab(float dt);
    void endDockGrab();
    std::optional<DockHit> dockHits[2];
    Spatial::DockItem dockPressed[2] = {Spatial::DockItem::None, Spatial::DockItem::None};
    std::optional<FrameArt::Dock> dockArt;
    // Game mode: the controllers feed Rift Home's virtual gamepad instead of pointing.
    bool gameMode = false;
    VirtualGamepad gamepad;
    //! The other VR apps connected to the runtime (via libmonado): Home's cards switch to them.
    std::shared_ptr<RuntimeApps> runtimeApps;
    std::optional<Clock::time_point> gameMenuDownAt; //!< the left menu button held: a tap is Start, a second leaves
    int gameStartFrames = 0; //!< Start held this many more frames (a tap)
    bool gameLeaving = false; //!< left by holding the menu button: ignore it until it is let go
    void setGameMode(LayerBridge &bridge, bool on);
    bool gameHoldHinted = false; //!< "keep holding" said for this hold of the menu button
    //! A short message where the user looks (game mode left the user "stuck", no way back shown).
    std::optional<Clock::time_point> hintUntil;
    Spatial::Pose hintPose;
    void showHint(const QString &title, const QString &text, int seconds);
    /*!
     * Screenshot: one picture of what the user sees, saved as `~/Pictures/RiftHome/screenshots/<time>.png`. The
     * frame's layers (as sent to the runtime: where they are, and their pixels read back at full size) are drawn again
     * from the head by Xr::ViewShot on a worker thread; the controllers are left out. With
     * RIFT_HOME_SCREENSHOT_LAYERS=1 every layer is also dumped as its own file into a folder of the same name (HDR
     * and float layers as .rlof half floats, tools/rlof.py; 8-bit ones as PNG) with layers.txt, for debugging.
     */
    void saveScreenshot();
    //! The layers of the frame being built, for the screenshot (cleared with each frame's layers).
    std::vector<ShotLayer> shotLayers;
    //! A layer's pass image in host memory: the buffer and its memory are the caller's to free.
    struct Readback {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        int width = 0;
        int height = 0;
        bool half = false;
        bool shown = false; //!< the copy made for its swapchain (through its lens), not the full-size picture
    };
    bool readBack(const SurfaceLayer &layer, Readback &out);
    //! The environment variable's debugging dump: every layer as its own file (saveScreenshot).
    void saveLayerDump(const QString &dir);
    //! The controllers' inputs this frame (grips by their squeeze) and the actions their bindings set off.
    Spatial::InputMask inputsDown = 0;
    Spatial::BindingTracker bindingTracker;
    Spatial::BindingTracker::Result bindingResult;
    std::array<bool, 2> gripDown{};
    //! options.buttons as it takes effect (the menu button opens Home when nothing else leads there), and what that was made of.
    Spatial::ButtonMap effectiveButtons;
    Spatial::ButtonMap effectiveFrom;
    bool effectiveReady = false;
    //! Recording a binding for Settings (RecordBinding over D-Bus): the next inputs pressed, until all are let go.
    bool recordingBinding = false;
    Clock::time_point recordingDeadline;
    Spatial::BindingRecorder bindingRecorder;
    //! Nothing fires from the inputs held when a recording ended until they are let go.
    bool inputsQuiet = false;
    int recordCommand = 0; //!< 1: start recording, 2: cancel (from XrCompositor::startBindingRecording, taken on the next frame)
    /*!
     * The lens test (Settings, Display & Room; XrCompositor::showLensTest): only it is shown, a picture for each eye
     * fixed on its lens's axis, until any button is pressed (Arming: shown, waiting for what was held when it opened to
     * be let go) or kLensTestLongest has passed.
     */
    enum class LensTest {
        Off,
        Arming,
        Shown,
    };
    LensTest lensTest = LensTest::Off;
    bool lensTestCommand = false; //!< asked for (taken on the next frame)
    bool lensTestQuiet = false; //!< since it ended: the controllers press nothing until all is let go
    Clock::time_point lensTestUntil;
    Spatial::Pose lensEyes[2]; //!< the eyes in VIEW space, this frame
    bool lensEyesValid = false;
    float lensDensity = 0.0f; //!< the panel's pixels a radian at the lens centre: the picture's
    int lensSpacing = -1; //!< the lens spacing painted (mm; 0: not known; -1: not painted)
    bool lensRuntimeCross = false; //!< the runtime draws the cross onto the panel (the picture leaves the middle black)
    //! Each frame: the test asked for started, the eyes located, the picture painted again when the spacing changed.
    void updateLensTest(XrTime displayTime);
    void endLensTest(const char *why);
    std::function<void(const QString &)> bindingRecorded; //!< the binding's name, empty when none (XR thread)
    //! Whether a button of @p hand given @p action is held; @p stickQuiet: a thumbstick's press counts (not just scrolled).
    bool actionHeld(int hand, Spatial::ButtonAction action, bool stickQuiet) const;
    //! What a button action does (the dock's items that have a binding, and the keyboard, screenshot and recline).
    void performAction(LayerBridge &bridge, Spatial::ButtonAction action);
    void endRecording(const QString &binding);
    int screenshotInFrames = 0; //!< from the dock: taken once the dock has gone
    bool screenshotPending = false;
    bool dragArt = false; //!< the drag badge is drawn
    //! A hand at rest: its ray hides after a while (Settings), until it moves or a button is pressed.
    struct HandRest {
        Spatial::Vec3 direction;
        Spatial::Vec3 position;
        Clock::time_point activeAt{};
        bool hidden = false;
        bool swallowTrigger = false; //!< the pull that woke the ray: not a click
    };
    HandRest handRest[2];
    bool wasDragging = false; //!< a drag and drop was in progress last frame (a tap when it starts and when it drops)
    // Notifications (Rift Home's notification server on the main thread): the newest as a card above
    // the dock's place for a few seconds, all of them in a list above the dock (its bell).
    uint64_t noteRevision = ~0ull;
    std::vector<Notification> notes; //!< newest first
    uint32_t noteCard = 0; //!< whose card shows (0: none)
    Spatial::Pose noteCardPose;
    bool notesOpen = false; //!< the dock's list
    struct NoteHit {
        bool card = false; //!< on the card (else on the list)
        Spatial::NotificationHit hit;
        float distance = 0.0f;
        Spatial::Vec3 point;
    };
    std::optional<NoteHit> noteHits[2];
    std::optional<NoteHit> notePressed[2];
    std::optional<std::tuple<uint64_t, int, int>> noteCardArt, noteListArt; //!< (revision, hovered part, hovered row)
    void takeNotifications(LayerBridge &bridge);
    bool noteCardShown() const;
    //! The action buttons of the card's notification, and of the list's shown rows.
    int noteCardActions() const;
    std::vector<int> noteListActions() const;
    Spatial::Pose noteListPose() const;
    std::optional<NoteHit> noteHitTest(Spatial::Vec3 origin, Spatial::Vec3 direction) const;
    void performNote(LayerBridge &bridge, const NoteHit &hit);
    // Home fades the windows out, cinema mode the other windows and the room's light: 0..1, eased.
    float homeFade = 0.0f;
    float cinemaFade = 0.0f;
    int homePlateArt = -1; //!< the app whose enlarged plate is drawn (the one under the ray)
    struct CinemaBefore {
        int windowId = 0;
        bool fullscreen = false;
        bool maximized = false;
    } cinemaBefore;
    // Self-test steps the frame code acts on (they need the bridge).
    std::optional<Spatial::FrameControl> selfTestMenu; //!< a frame menu action the self-test does as its button would
    std::optional<Spatial::DockItem> selfTestDock; //!< a dock item the self-test presses
    bool settingsToFront = false; //!< Settings was started from the dock: its window goes in front once it appears
    int settingsSeen = 0; //!< the Settings window last seen: a new one (a password prompt, the dock) comes in front
    LayerBridge *bridgeForStatus = nullptr; //!< the volume for the dock
    bool visualsUploaded = false;
    bool savePending = false;
    Clock::time_point lastSave = Clock::now();
    std::shared_ptr<FileWriter> layoutWriter; //!< the placements written off the frame thread
    // The scripted self-test (--xr-selftest): a synthetic right hand.
    bool selfTestSeenFocus = false;
    Clock::time_point focusedAt;
    int selfTestStep = -1;
    int selfTestWindow = 0;
    Spatial::Vec3 selfTestGrabDirection;
    Spatial::Vec3 selfTestLocal; //!< a frame control's point, window-local, when its drag began
    bool selfTestReported = false;

    // Counted per 10 s.
    int frames = 0;
    int copies = 0;
    int deferred = 0;
    int notShown = 0;
    int skipped = 0; //!< buffers of windows out of view kept for later, not copied (copies cost frames)
    int rescaled = 0; //!< filtered copies made again from the full-size image (a window nearer or farther, no new buffer)
    //! Where a frame's time goes (86-88 frames a second with the controllers): milliseconds from
    //! xrBeginFrame to xrEndFrame's return, the copies (with their wait), the controllers, xrEndFrame; sum and most.
    struct StageTime {
        double sum = 0.0;
        double most = 0.0;
        double last = 0.0;
        void add(double ms)
        {
            sum += ms;
            most = std::max(most, ms);
            last = ms;
        }
    };
    StageTime workTime, copyTime, copyWaitTime, controllerTime, endTime, otherTime;
    double eyeWaitLast = 0.0; //!< this frame's wait for the last frame's 3D eyes on the card (waitEyeWork)
    // Inside the copies, a frame's total of each: layers destroyed (their swapchains), waits for swapchain images, dmabuf
    // imports, and recording the passes (imports included).
    StageTime destroyTime, imageWaitTime, importTime, recordTime, finishTime; // finish: images released, imports freed
    StageTime spareTime; //!< spare swapchains destroyed (one a frame at most)
    double frameImportMs = 0.0;
    StageTime swapchainTime; //!< each xrCreateSwapchain (a layer new or of another size): sum and most, and how many
    int swapchainCount = 0;
    int frameSwapchainsStart = 0; //!< swapchainCount when this frame began (its budget: kNewSwapchainsAFrame)
    int frameLayerSetups = 0; //!< layers set up this frame (budget: kLayerSetupsAFrame)
    std::vector<uint64_t> shmImagesGone; //!< surfaces whose kept shm picture went (destroyLayer): told to the bridge at the copies
    int slowFrames = 0; //!< frames whose own work took more than 9 ms (of the 11.1 a frame has)
    size_t lastLayerCount = 0;
    Clock::time_point statsSince = Clock::now();
    XrResult lastEndFrame = XR_SUCCESS;

    bool check(XrResult result, const char *what) const
    {
        if (XR_SUCCEEDED(result)) {
            return true;
        }
        char name[XR_MAX_RESULT_STRING_SIZE] = {};
        if (instance == XR_NULL_HANDLE || XR_FAILED(xrResultToString(instance, result, name))) {
            std::snprintf(name, sizeof(name), "%d", int(result));
        }
        qCWarning(lcXr) << what << "failed:" << name;
        return false;
    }

    int32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags) const
    {
        for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; ++i) {
            if ((bits & (1u << i)) && (memoryProperties.memoryTypes[i].propertyFlags & flags) == flags) {
                return int32_t(i);
            }
        }
        return -1;
    }
    /*!
     * Memory the CPU reads a whole picture from once the card copied it there (screenshots, layer dumps): cached in the
     * CPU's caches where the card has such (NVIDIA's first host memory is uncached, write-combined: fast to write, but
     * each plain read of it goes to the memory itself; a screenshot took about 14 s, now 1), else the first the CPU sees.
     * (Not the probes: readVideo3dProbes.)
     */
    int32_t readBackMemoryType(uint32_t bits) const
    {
        const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        const int32_t cached = memoryType(bits, host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        return cached >= 0 ? cached : memoryType(bits, host);
    }

    template<typename F>
    F proc(const char *name) const
    {
        PFN_xrVoidFunction f = nullptr;
        xrGetInstanceProcAddr(instance, name, &f);
        return reinterpret_cast<F>(f);
    }

    bool init();
    void shutdown();
    void pollEvents(bool &exit);
    void frame(LayerBridge &bridge, const Options &options);
    //! @p passWidth x @p passHeight: the pass image's size, the whole buffer's (the picture a crop of it); 0: the picture's.
    //! @p apart: a new layer's swapchain and pass image may be made off the frame thread (its client sends a picture every
    //! frame: a video); false returned meanwhile with swapchainPending set (the caller keeps its buffer for the next frame).
    bool ensureSwapchain(SurfaceLayer &layer, const Target &target, int width, int height, int passWidth = 0, int passHeight = 0, bool apart = false);
    bool swapchainPending = false;
    /*!
     * A new layer's swapchain made off the frame thread (a 4K one held the frame 10-20 ms: the runtime's images imported
     * into this device): the layer shows from the frame it is ready; until then the surface it replaces stays shown
     * (holdReplacedSurfaces). Ones whose layer went first are kept as spares when ready.
     */
    struct PendingSwapchain {
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 0;
        uint32_t height = 0;
        std::future<MadeSwapchain> made;
    };
    std::unordered_map<const SurfaceLayer *, PendingSwapchain> pendingSwapchains;
    std::vector<PendingSwapchain> orphanSwapchains; //!< their layer gone before they were ready
    std::unordered_map<const SurfaceLayer *, PendingPassImage> pendingPassImages;
    std::vector<PendingPassImage> orphanPassImages; //!< freed once made
    void collectOrphanSwapchains(bool wait);
    //! @p layer's swapchain takes a picture of @p width x @p height (at its level) as it is: no new one needed.
    bool swapchainFits(const SurfaceLayer &layer, VkFormat format, int width, int height) const;
    /*!
     * The level @p layer shows next at @p width x @p height (Spatial::Sharpness), never one recordShow() cannot make
     * (filtering off; a surface too small to be made smaller): it would set it back and it would be asked for again
     * every frame, each time with a swapchain of another size (a browser's 1x1 surface near: a new swapchain every
     * frame, frames late as the head turned).
     */
    int levelNext(const SurfaceLayer &layer, int width, int height) const
    {
        const int next = Spatial::Sharpness::nextLevel(layer.level, layer.wantLevel, width, height);
        if (next == Spatial::Sharpness::kUpLevel ? sharpOff && !layer.lens : next > 0 && sharpOff) {
            return 0;
        }
        return next;
    }
    void destroyLayer(uint64_t id);
    bool createWindowPass();
    bool createImage(VkFormat format, int width, int height, VkImageUsageFlags usage, VkImage &image, VkDeviceMemory &memory);
    bool createImageNow(VkFormat format, int width, int height, VkImageUsageFlags usage, VkImage &image, VkDeviceMemory &memory);
    double frameImageMs = 0.0; //!< this frame's image creation (pass images, filtered copies, eyes), for the copies' parts
    int imagesMade = 0; //!< in the last 10 s
    // Client shm pictures uploaded (10 s): how many, how many as only their changed part, MB sent and MB had all been sent.
    int shmPictures = 0;
    int shmParts = 0;
    double shmSentMegabytes = 0.0;
    double shmWholeMegabytes = 0.0;
    StageTime imageMakeTime;
    //! @p planes from @p firstPlane (all: -1) as one image of @p width x @p height (0: the buffer's).
    bool importDmabuf(const BufferHandoff &buffer, VkFormat format, int firstPlane, int planes, int width, int height, VkImage &image,
                      VkDeviceMemory &memory);
    //! A client dmabuf's images, P010 as two (@p yuv); thread-safe (the Importer's thread runs it too).
    std::optional<ImportedBuffer> importBuffer(const BufferHandoff &buffer, VkFormat first, bool yuv);
    /*!
     * A client dmabuf's images for a copy: its kept import (importCache), or a new one, kept when the buffer has an id
     * (else freed with the frame's @p imports). @p chroma: P010's second plane (@p yuv).
     */
    bool dmabufSources(const BufferHandoff &buffer, VkFormat format, bool yuv, std::vector<std::pair<VkImage, VkDeviceMemory>> &imports,
                       VkImage &source, VkImage &chroma);
    //! Client images change hands for each use: taken from the client (foreign queue) before, handed back after.
    void takeFromClient(VkImage image);
    void handBackToClient(VkImage image);
    //! Frees @p imported: with the frame's other imports (@p later) once the frame's copies are done, or else off the
    //! frame thread (freeLater).
    void dropImport(const ImportedBuffer &imported, std::vector<std::pair<VkImage, VkDeviceMemory>> *later);
    //! Any thread: @p imported's objects destroyed now.
    static void destroyImportNow(VkDevice device, const ImportedBuffer &imported);
    //! Vulkan objects nothing uses any more, freed on the Importer's thread (freeing big images and imports cost the
    //! frame up to 14 ms), or here without it.
    void freeLater(std::function<void()> free);
    //! @p image and @p memory (either may be null) freed later (freeLater).
    void freeImageLater(VkImage image, VkDeviceMemory memory);
    //! At a frame's start (no copy in flight): imports of buffers gone, unused a while, or past the most kept.
    void pruneImports(const LayerBridge::Frame &taken);
    VkImage uploadShm(SurfaceLayer &layer, const BufferHandoff &buffer, VkFormat format);
    VkImageView view(VkImage image, VkFormat format, VkImageUsageFlags usage);
    bool recordCopy(SurfaceLayer &layer, const BufferHandoff &buffer, VkImage swapchainImage, const Target &target,
                    const SurfaceGeometry &geometry, bool outline, float radius, std::vector<std::pair<VkImage, VkDeviceMemory>> &imports);
    bool recordShow(SurfaceLayer &layer, VkImage swapchainImage);
    void barrier(VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                 uint32_t srcFamily = VK_QUEUE_FAMILY_IGNORED, uint32_t dstFamily = VK_QUEUE_FAMILY_IGNORED);
    void logStats();
    void interact(LayerBridge &bridge, XrTime displayTime, float dt);
    void layoutChrome();
    std::optional<ChromeHit> chromeHitTest(Spatial::Vec3 origin, Spatial::Vec3 direction);
    void beginChromeDrag(int hand, const ChromeHit &hit);
    void endChromeDrag(LayerBridge &bridge, int hand);
    void performMenu(LayerBridge &bridge, int hand, int windowId, Spatial::FrameControl control);
    //! layout.makeMain() with what it did logged: where the window went and which windows moved aside for it (Settings
    //! once opened over Chromium instead of moving it aside).
    void makeMain(int windowId, const char *why);
    bool releasedNear(int hand, const ChromeDrag &drag) const;
    void updateChromeArt();
    void openKeyboard(bool automatic, float azimuth);
    Spatial::Quat facingEye(Spatial::Vec3 position) const;
    void beginKeyboardGrab(int hand, bool byGrip, const KeyHit &hit);
    void updateKeyboardGrab(float dt);
    void endKeyboardGrab();
    void closeKeyboard(LayerBridge &bridge);
    std::optional<KeyHit> keyboardHitTest(Spatial::Vec3 origin, Spatial::Vec3 direction) const;
    void sendKeys(LayerBridge &bridge, const std::vector<Spatial::KeyEvent> &events);
    void openLauncher(bool open);
    int homeHovered() const; //!< the app (index in options.apps) under a ray in home, -1 if none
    void openDock(bool open);
    //! Recline on (the arrangement turns to @p view, a head in the room) or off (back upright), over half a second.
    void setRecline(bool on, const Spatial::Pose &view);
    std::optional<DockHit> dockHitTest(Spatial::Vec3 origin, Spatial::Vec3 direction) const;
    void performDock(LayerBridge &bridge, int hand, Spatial::DockItem item);
    //! The Settings app's window (app id org.rifthome.settings), or 0.
    //! Shown while a film plays in cinema mode: the film's window, and Settings over it (Settings
    //! did not open in cinema mode; the room's light during a film is set there).
    bool shownInCinema(int windowId) const
    {
        return windowId == layout.cinemaWindow() || (windowId != 0 && windowId == settingsWindow());
    }
    int settingsWindow() const
    {
        for (const auto &[id, window] : layout.windows()) {
            if (window.appId == "org.rifthome.settings") {
                return id;
            }
        }
        return 0;
    }
    std::optional<CellHit> launcherHitTest(Spatial::Vec3 origin, Spatial::Vec3 direction) const;
    QString labelFor(int windowId, Spatial::FrameControl control) const;
    bool selfTestHand(XrInput::Hand &hand);
    //! Settings changed (XR thread): new art in the new style, the room rebuilt off the frame loop when its photo changed.
    void applySettings(const XrCompositor::LiveSettings &settings);
    //! A new room being built from a photo on its own thread (shared: Impl is reset by assignment at shutdown).
    struct EnvironmentJob {
        std::mutex mutex;
        bool done = false;
        bool finished = false; //!< its thread has ended: joining it is instant
        RoomImage room;
        bool panorama = false;
        std::thread thread;
        ~EnvironmentJob()
        {
            if (thread.joinable()) {
                thread.join();
            }
        }
    };
    std::shared_ptr<EnvironmentJob> environmentJob;
    //! Rooms still loading when another was chosen (the room chooser invites trying a few): dropped once their thread
    //! has ended, never joined on this thread while a large picture is still being read.
    std::vector<std::shared_ptr<EnvironmentJob>> retiredEnvironmentJobs;
    void retireEnvironmentJob()
    {
        if (environmentJob) {
            retiredEnvironmentJobs.push_back(std::move(environmentJob));
            environmentJob.reset();
        }
    }
    void saveLayout(bool force);
    void uploadVisuals(LayerBridge::Frame &frame);
    void loadEnvironment();
};

bool XrCompositor::Impl::init()
{
    uint32_t count = 0;
    xrEnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr);
    std::vector<XrExtensionProperties> available(count, {XR_TYPE_EXTENSION_PROPERTIES});
    xrEnumerateInstanceExtensionProperties(nullptr, count, &count, available.data());
    bool vulkan2 = false;
    for (const XrExtensionProperties &p : available) {
        vulkan2 |= std::strcmp(p.extensionName, XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME) == 0;
        hdrExtension |= std::strcmp(p.extensionName, XR_MNDX_COMPOSITION_LAYER_HDR_EXTENSION_NAME) == 0;
        cylinderLayers |= std::strcmp(p.extensionName, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME) == 0;
        equirectLayers |= std::strcmp(p.extensionName, XR_KHR_COMPOSITION_LAYER_EQUIRECT2_EXTENSION_NAME) == 0;
        colorScaleLayers |= std::strcmp(p.extensionName, XR_KHR_COMPOSITION_LAYER_COLOR_SCALE_BIAS_EXTENSION_NAME) == 0;
        blurLayers |= std::strcmp(p.extensionName, XR_MNDX_COMPOSITION_LAYER_BACKDROP_BLUR_EXTENSION_NAME) == 0;
        timespecTime |= std::strcmp(p.extensionName, XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME) == 0;
        presenceExtension |= std::strcmp(p.extensionName, XR_EXT_USER_PRESENCE_EXTENSION_NAME) == 0;
    }
    if (!vulkan2) {
        qCWarning(lcXr) << "the OpenXR runtime has no XR_KHR_vulkan_enable2 (is XR_RUNTIME_JSON RiftLinux's runtime?)";
        return false;
    }
    std::vector<const char *> extensions{XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
    if (hdrExtension) {
        extensions.push_back(XR_MNDX_COMPOSITION_LAYER_HDR_EXTENSION_NAME);
    }
    if (cylinderLayers) {
        extensions.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
    }
    if (equirectLayers) {
        extensions.push_back(XR_KHR_COMPOSITION_LAYER_EQUIRECT2_EXTENSION_NAME);
    }
    if (colorScaleLayers) {
        extensions.push_back(XR_KHR_COMPOSITION_LAYER_COLOR_SCALE_BIAS_EXTENSION_NAME);
    }
    if (timespecTime) {
        extensions.push_back(XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME); // a live room's head poses at their own moments
    }
    if (presenceExtension) {
        extensions.push_back(XR_EXT_USER_PRESENCE_EXTENSION_NAME); // (a start because the headset was picked up: kPickedUpWait)
    }
    if (blurLayers) {
        extensions.push_back(XR_MNDX_COMPOSITION_LAYER_BACKDROP_BLUR_EXTENSION_NAME);
        qCInfo(lcXr) << "frosted glass: the runtime blurs behind Rift Home's glass (XR_MNDX_composition_layer_backdrop_blur)";
        FrameArt::setFrostedGlass(true);
    }

    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strncpy(ici.applicationInfo.applicationName, appName().c_str(), XR_MAX_APPLICATION_NAME_SIZE - 1);
    std::strncpy(ici.applicationInfo.engineName, "Rift Home", XR_MAX_ENGINE_NAME_SIZE - 1);
    ici.applicationInfo.applicationVersion = 1;
    ici.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ici.enabledExtensionCount = uint32_t(extensions.size());
    ici.enabledExtensionNames = extensions.data();
    if (!check(xrCreateInstance(&ici, &instance), "xrCreateInstance")) {
        return false;
    }
    XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
    xrGetInstanceProperties(instance, &ip);

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!check(xrGetSystem(instance, &sgi, &system), "xrGetSystem")) {
        return false;
    }
    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    XrSystemUserPresencePropertiesEXT presence{XR_TYPE_SYSTEM_USER_PRESENCE_PROPERTIES_EXT};
    if (presenceExtension) {
        sp.next = &presence;
    }
    xrGetSystemProperties(instance, system, &sp);
    presenceSupported = presenceExtension && presence.supportsUserPresence;
    maxLayers = sp.graphicsProperties.maxLayerCount;
    qCInfo(lcXr).noquote() << "runtime" << ip.runtimeName << "| system" << sp.systemName << "| max layers" << maxLayers
                           << "| HDR layer descriptions (XR_MNDX_composition_layer_hdr):" << (hdrExtension ? "yes" : "NO")
                           << "| worn or not (XR_EXT_user_presence):" << (presenceSupported ? "yes" : "no");

    if (timespecTime) {
        timeToTimespec = proc<PFN_xrConvertTimeToTimespecTimeKHR>("xrConvertTimeToTimespecTimeKHR");
        timespecToTime = proc<PFN_xrConvertTimespecTimeToTimeKHR>("xrConvertTimespecTimeToTimeKHR");
    }
    auto getRequirements = proc<PFN_xrGetVulkanGraphicsRequirements2KHR>("xrGetVulkanGraphicsRequirements2KHR");
    auto createVkInstance = proc<PFN_xrCreateVulkanInstanceKHR>("xrCreateVulkanInstanceKHR");
    auto getVkDevice = proc<PFN_xrGetVulkanGraphicsDevice2KHR>("xrGetVulkanGraphicsDevice2KHR");
    auto createVkDevice = proc<PFN_xrCreateVulkanDeviceKHR>("xrCreateVulkanDeviceKHR");
    if (!getRequirements || !createVkInstance || !getVkDevice || !createVkDevice) {
        qCWarning(lcXr) << "XR_KHR_vulkan_enable2 functions missing";
        return false;
    }
    XrGraphicsRequirementsVulkan2KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    if (!check(getRequirements(instance, system, &requirements), "xrGetVulkanGraphicsRequirements2KHR")) {
        return false;
    }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Rift Home VR";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo vici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    vici.pApplicationInfo = &app;
    XrVulkanInstanceCreateInfoKHR xvici{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    xvici.systemId = system;
    xvici.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
    xvici.vulkanCreateInfo = &vici;
    VkResult vr = VK_SUCCESS;
    if (!check(createVkInstance(instance, &xvici, &vkInstance, &vr), "xrCreateVulkanInstanceKHR") || vr != VK_SUCCESS) {
        qCWarning(lcXr) << "Vulkan instance:" << vr;
        return false;
    }
    XrVulkanGraphicsDeviceGetInfoKHR gdi{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    gdi.systemId = system;
    gdi.vulkanInstance = vkInstance;
    if (!check(getVkDevice(instance, &gdi, &physical), "xrGetVulkanGraphicsDevice2KHR")) {
        return false;
    }
    VkPhysicalDeviceProperties pp{};
    vkGetPhysicalDeviceProperties(physical, &pp);
    vkGetPhysicalDeviceMemoryProperties(physical, &memoryProperties);
    // The runtime's card is the headset's: its PCI address kept for the next start (GpuProfile reads it: the CV1 shows
    // its display only once a runtime wakes it), and a different card than Rift Home's said so.
    {
        uint32_t extensionCount = 0;
        vkEnumerateDeviceExtensionProperties(physical, nullptr, &extensionCount, nullptr);
        std::vector<VkExtensionProperties> extensions(extensionCount);
        vkEnumerateDeviceExtensionProperties(physical, nullptr, &extensionCount, extensions.data());
        if (std::any_of(extensions.begin(), extensions.end(), [](const VkExtensionProperties &e) {
                return std::strcmp(e.extensionName, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME) == 0;
            })) {
            VkPhysicalDevicePCIBusInfoPropertiesEXT bus{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            properties.pNext = &bus;
            vkGetPhysicalDeviceProperties2(physical, &properties);
            const QString pci = QString::asprintf("%04x:%02x:%02x.%x", bus.pciDomain, bus.pciBus, bus.pciDevice, bus.pciFunction);
            if (!options.headsetCardFile.isEmpty()) {
                QFile kept(options.headsetCardFile);
                const QString before = kept.open(QIODevice::ReadOnly) ? QString::fromLatin1(kept.readAll()).trimmed() : QString();
                kept.close();
                if (before != pci) {
                    QSaveFile file(options.headsetCardFile);
                    if (file.open(QIODevice::WriteOnly) && file.write(pci.toLatin1() + '\n') > 0 && file.commit()) {
                        qCInfo(lcXr).noquote() << "the headset's card:" << pp.deviceName << "at" << pci << "(kept for the next start)";
                    }
                }
            }
            if (!options.renderCardPci.isEmpty() && options.renderCardPci != pci) {
                qCWarning(lcXr).noquote() << "the headset is on" << pp.deviceName << "at" << pci << "but Rift Home renders on the card at"
                                          << options.renderCardPci << "(apps' pictures cross between cards): it starts on the headset's next time";
            }
        }
    }

    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, families.data());
    bool found = false;
    for (uint32_t i = 0; i < familyCount && !found; ++i) {
        if ((families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            queueFamily = i;
            found = true;
        }
    }
    if (!found) {
        qCWarning(lcXr) << "no graphics+compute queue";
        return false;
    }

    uint32_t extensionCount = 0;
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &extensionCount, nullptr);
    std::vector<VkExtensionProperties> deviceExtensions(extensionCount);
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &extensionCount, deviceExtensions.data());
    const auto has = [&](const char *name) {
        for (const VkExtensionProperties &e : deviceExtensions) {
            if (std::strcmp(e.extensionName, name) == 0) {
                return true;
            }
        }
        return false;
    };
    std::vector<const char *> enabled;
    for (const char *name : {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                             VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME}) {
        if (has(name)) {
            enabled.push_back(name);
        }
    }
    dmabufImport = enabled.size() == 3;
    if (has(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
        enabled.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
        queueFamilyForeign = true;
    }

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(enabled.size());
    dci.ppEnabledExtensionNames = enabled.data();
    XrVulkanDeviceCreateInfoKHR xdci{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    xdci.systemId = system;
    xdci.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
    xdci.vulkanPhysicalDevice = physical;
    xdci.vulkanCreateInfo = &dci;
    if (!check(createVkDevice(instance, &xdci, &device, &vr), "xrCreateVulkanDeviceKHR") || vr != VK_SUCCESS) {
        qCWarning(lcXr) << "Vulkan device:" << vr;
        return false;
    }
    vkGetDeviceQueue(device, queueFamily, 0, &queue);
    getMemoryFdProperties = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdPropertiesKHR"));
    dmabufImport = dmabufImport && getMemoryFdProperties;

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = queueFamily;
    vkCreateCommandPool(device, &cpci, nullptr, &pool);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(device, &cbai, &cmd);
    vkAllocateCommandBuffers(device, &cbai, &eyeCmd);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(device, &fci, nullptr, &fence);
    vkCreateFence(device, &fci, nullptr, &eyeFence);
    if (const uint32_t bits = families[queueFamily].timestampValidBits; bits > 0 && pp.limits.timestampPeriod > 0.0f) {
        VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qpci.queryCount = 2;
        if (vkCreateQueryPool(device, &qpci, nullptr, &eyeQueries) == VK_SUCCESS) {
            timestampPeriod = pp.limits.timestampPeriod;
            timestampMask = bits >= 64 ? ~0ull : ((1ull << bits) - 1ull);
        } else {
            eyeQueries = VK_NULL_HANDLE;
        }
    }
    if (!createWindowPass()) {
        return false;
    }

    XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    binding.instance = vkInstance;
    binding.physicalDevice = physical;
    binding.device = device;
    binding.queueFamilyIndex = queueFamily;
    binding.queueIndex = 0;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = system;
    if (!check(xrCreateSession(instance, &sci, &session), "xrCreateSession")) {
        return false;
    }
    runtimeApps = std::make_shared<RuntimeApps>(appName());
    runtimeApps->start();
    XrReferenceSpaceCreateInfo rsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rsci.poseInReferenceSpace.orientation.w = 1.0f;
    if (!check(xrCreateReferenceSpace(session, &rsci, &space), "xrCreateReferenceSpace")) {
        return false;
    }
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    if (!check(xrCreateReferenceSpace(session, &rsci, &viewSpace), "xrCreateReferenceSpace (view)")) {
        return false;
    }
    inputReady = input.init(instance, session);
    loadEnvironment();
    liveViewSource = firstAvailableLiveRoom();
    Spatial::DockLayout::liveViewShown = !liveViewSource.isEmpty();
    Spatial::menuHas3d = video3dPipelines; // 3D films need no setup: the button is there whenever 3D can be shown
    if (!liveViewSource.isEmpty()) {
        qCInfo(lcXr).noquote() << "live view:" << liveViewSource << "(the dock's eye, or its button)";
    }
    for (const Options::AppWindow &app : options.appWindows) {
        layout.setAppWindowDefaults(app.appId, app.widthMeters, app.follow, app.distanceMeters);
    }
    if (!options.stateFile.isEmpty()) {
        QFile file(options.stateFile);
        if (file.open(QIODevice::ReadOnly)) {
            const QJsonObject state = QJsonDocument::fromJson(file.readAll()).object();
            layout.load(state);
            const auto place = [&](const char *name, float &azimuth, float &distance, float &height, float maxAzimuth, float minDistance,
                                   float maxDistance, float lowest, float highest) {
                const QJsonObject o = state.value(QLatin1String(name)).toObject();
                if (!o.isEmpty()) {
                    azimuth = std::clamp(float(o.value(QStringLiteral("azimuth")).toDouble(azimuth)), -maxAzimuth, maxAzimuth);
                    distance = std::clamp(float(o.value(QStringLiteral("distance")).toDouble(distance)), minDistance, maxDistance);
                    height = std::clamp(float(o.value(QStringLiteral("height")).toDouble(height)), lowest, highest);
                }
            };
            place("dock", dockAzimuth, dockDistance, dockHeight, kDockMaxAzimuth, kDockMinDistance, kDockMaxDistance, kDockLowest, kDockHighest);
            place("keyboard", keyboardAzimuth, keyboardDistance, keyboardHeight, 0.8f, 0.3f, 1.2f, -0.9f, 0.1f);
            qCInfo(lcXr).noquote() << "window placements from" << options.stateFile;
        }
    }

    // The runtime's 1:1 size at the lens centre (RiftLinux asks applications for it): sharp windows' density.
    uint32_t viewCount = 0;
    xrEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &viewCount, nullptr);
    std::vector<XrViewConfigurationView> configViews(viewCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    if (viewCount > 0
        && XR_SUCCEEDED(xrEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, viewCount,
                                                          &viewCount, configViews.data()))) {
        eyeWidth = configViews[0].recommendedImageRectWidth;
    }

    uint32_t formatCount = 0;
    xrEnumerateSwapchainFormats(session, 0, &formatCount, nullptr);
    std::vector<int64_t> formats(formatCount);
    xrEnumerateSwapchainFormats(session, formatCount, &formatCount, formats.data());
    swapchainFormats.insert(formats.begin(), formats.end());
    QStringList formatNames;
    for (int64_t f : formats) {
        formatNames << QString::number(f);
    }

    qCInfo(lcXr).noquote() << "Vulkan" << pp.deviceName << "| dmabuf import:" << (dmabufImport ? "yes" : "NO")
                           << "| foreign queue family:" << (queueFamilyForeign ? "yes" : "no")
                           << "| swapchain formats (VkFormat):" << formatNames.join(QLatin1Char(','));
    createControllerLayer(); // knowing the swapchain formats (HDR: 16-bit float)
    if (dmabufImport) {
        importer = std::make_shared<Importer>(
            swapchainFormats,
            [this](const BufferHandoff &buffer, VkFormat first, bool yuv) {
                return importBuffer(buffer, first, yuv);
            },
            [device = device](const ImportedBuffer &imported) {
                destroyImportNow(device, imported);
            },
            kImportsKept);
    }
    return true;
}

bool XrCompositor::Impl::bufferReady(const BufferHandoff &buffer)
{
    if (buffer.acquireFence >= 0 && !fenceSignalled(buffer.acquireFence)) {
        return false;
    }
    if (buffer.kind != BufferHandoff::Kind::Dmabuf || !importer) {
        return true; // (without the Importer, imported in the frame)
    }
    const std::optional<Target> target = chooseTarget(buffer.plan, buffer.drmFormat, swapchainFormats, false);
    if (!target) {
        return true; // never shown: nothing to wait for
    }
    const bool yuv = yuvDmabuf(*target, buffer);
    const std::string key = importKey(buffer, yuv ? lumaFormat(buffer.drmFormat) : target->source, yuv);
    return key.empty() || importCache.contains(key) || failedImports.contains(key);
}

void XrCompositor::Impl::holdReplacedSurfaces(LayerBridge &bridge, LayerBridge::Frame &taken)
{
    constexpr auto kLongest = std::chrono::milliseconds(250);
    const Clock::time_point now = Clock::now();
    frameSwapchainsStart = swapchainCount;
    frameLayerSetups = 0;
    std::map<int, WindowPlacement *> windows;
    for (WindowPlacement &window : taken.windows) {
        windows[window.windowId] = &window;
    }
    // Surfaces that left their window since the last frame, their picture still there: held. Windows whose surfaces
    // changed (some gone, some new): changing.
    std::unordered_set<int> changed;
    for (const auto &[windowId, before] : lastWindowSurfaces) {
        const auto window = windows.find(windowId);
        if (window == windows.end()) {
            continue; // the window went: nothing of it stays
        }
        for (const SurfacePlacement &surface : window->second->surfaces) {
            if (std::none_of(before.begin(), before.end(), [&](const SurfacePlacement &s) {
                    return s.surfaceId == surface.surfaceId;
                })) {
                changed.insert(windowId);
            }
        }
        for (size_t i = 0; i < before.size(); ++i) {
            const SurfacePlacement &surface = before[i];
            const bool still = std::any_of(window->second->surfaces.begin(), window->second->surfaces.end(), [&](const SurfacePlacement &s) {
                return s.surfaceId == surface.surfaceId;
            });
            const auto layer = layers.find(surface.surfaceId);
            if (!still) {
                changed.insert(windowId);
            }
            if (!still && layer != layers.end() && layer->second.hasImage && !lingering.contains(surface.surfaceId)) {
                lingering[surface.surfaceId] = Lingering{windowId, surface, i, now, false, 0};
            }
        }
    }
    lastWindowSurfaces.clear();
    for (const WindowPlacement &window : taken.windows) {
        lastWindowSurfaces[window.windowId] = window.surfaces;
    }
    for (uint64_t id : taken.destroyed) {
        pictureless.erase(id);
        if (const auto it = lingering.find(id); it != lingering.end()) {
            it->second.destroyed = true; // its layer stays while it lingers
            continue;
        }
        // Destroyed while its window still lists it (the scene comes a little after the surface's end: Firefox
        // destroys its video's surface and makes a new one in fullscreen every few seconds): its picture stays as it
        // is, a gone surface's, until its replacement's is shown. (Its layer went at once: for a frame the fullscreen
        // video was missing, the room seen through the page's hole for it.)
        const auto layer = layers.find(id);
        bool listed = false;
        for (WindowPlacement &window : taken.windows) {
            for (size_t i = 0; i < window.surfaces.size() && !listed; ++i) {
                if (window.surfaces[i].surfaceId == id) {
                    listed = true;
                    if (layer != layers.end() && layer->second.hasImage) {
                        lingering[id] = Lingering{window.windowId, window.surfaces[i], i, now, true, 0};
                    }
                }
            }
        }
        if (!lingering.contains(id)) {
            destroyLayer(id);
        }
    }
    // A window changes as a whole: an app's subsurfaces commit with their parent (Firefox gives its page the picture
    // with its video drawn in and takes the video's own surface away in one commit, and the other way back). From a
    // frame its surfaces changed, while any of its new pictures cannot be copied yet (the client's GPU still at it, its
    // memory not imported) or one of its surfaces has none yet, all its new pictures wait, and the surfaces it no longer
    // has stay; at most kLongest. (Each picture shown when it was ready by itself, the page's hole for its video showed
    // the room behind for a frame or two: shards of the window.) Otherwise each picture is shown when it is ready.
    changingWindowSurfaces.clear();
    std::unordered_set<int> held;
    for (WindowPlacement &window : taken.windows) {
        bool waiting = false;
        bool changing = false;
        for (const SurfacePlacement &surface : window.surfaces) {
            const auto buffer = taken.buffers.find(surface.surfaceId);
            const auto layer = layers.find(surface.surfaceId);
            const bool picture = layer != layers.end() && layer->second.hasImage;
            const bool pending = buffer != taken.buffers.end() && buffer->second;
            const bool ready = pending && bufferReady(*buffer->second); // copied this frame
            changing = changing || layer == layers.end();
            if (pending && !ready) {
                waiting = true;
            }
            if (picture || ready) {
                pictureless.erase(surface.surfaceId);
            } else {
                // No picture, none coming this frame: waited for a little (one that never gets one: not for long).
                const auto [since, added] = pictureless.try_emplace(surface.surfaceId, now);
                waiting = waiting || now - since->second <= kLongest;
            }
        }
        // A window changing as a whole (a new one too) gets the swapchains its new pictures need before they show, at most
        // kNewSwapchainsAFrame a frame, and waits until all are there: then they show together, as below, and no frame
        // makes many at once (a window opening made all of its own in one frame: 45 ms, refreshes skipped).
        if (changing || changed.contains(window.windowId) || windowHeld.contains(window.windowId)) {
            for (const SurfacePlacement &surface : window.surfaces) {
                const auto buffer = taken.buffers.find(surface.surfaceId);
                if (buffer == taken.buffers.end() || !buffer->second) {
                    continue;
                }
                const BufferHandoff &b = *buffer->second;
                const std::optional<Target> target = chooseTarget(b.plan, b.drmFormat, swapchainFormats, b.kind == BufferHandoff::Kind::Shm);
                if (!target) {
                    continue;
                }
                SurfaceLayer &layer = layers[surface.surfaceId];
                if (swapchainFits(layer, target->swapchain, b.shownWidth(), b.shownHeight())) {
                    continue;
                }
                if (swapchainCount - frameSwapchainsStart < kNewSwapchainsAFrame && frameLayerSetups < kLayerSetupsAFrame
                    && ensureSwapchain(layer, *target, b.shownWidth(), b.shownHeight(), b.width, b.height)) {
                    ++frameLayerSetups;
                    continue; // made now, ahead of its picture
                }
                waiting = true; // the next frame makes the next one
            }
        }
        if (changing) {
            for (const SurfacePlacement &surface : window.surfaces) {
                changingWindowSurfaces.insert(surface.surfaceId);
            }
        }
        auto heldIt = windowHeld.find(window.windowId);
        if (heldIt == windowHeld.end() && !changed.contains(window.windowId)) {
            continue; // not changing: each picture when it is ready
        }
        if (!waiting) {
            if (heldIt != windowHeld.end()) {
                static int told = 0;
                if (heldIt->second.second > 0 && told++ < 20) {
                    qCInfo(lcXr).noquote() << "window" << window.windowId << "changed as a whole: its new pictures waited" << heldIt->second.second
                                           << "frame(s) for each other";
                }
                windowHeld.erase(heldIt);
            }
            continue;
        }
        if (heldIt == windowHeld.end()) {
            heldIt = windowHeld.emplace(window.windowId, std::pair<Clock::time_point, int>{now, 0}).first;
        }
        if (now - heldIt->second.first > kLongest) {
            continue; // waited long enough: each picture as it comes
        }
        held.insert(window.windowId);
        ++heldIt->second.second;
        for (const SurfacePlacement &surface : window.surfaces) {
            if (auto buffer = taken.buffers.find(surface.surfaceId); buffer != taken.buffers.end() && buffer->second) {
                if (!bufferReady(*buffer->second) && buffer->second->kind == BufferHandoff::Kind::Dmabuf && importer) {
                    importer->request(*buffer->second); // (its import goes on meanwhile)
                }
                bridge.putBack(surface.surfaceId, std::move(buffer->second));
                taken.buffers.erase(buffer);
            }
        }
    }
    // Each gone surface held until every surface its window has now has its picture (its replacement's shown) and its
    // window's pictures are not waiting for each other, or at most kLongest.
    for (auto it = lingering.begin(); it != lingering.end();) {
        const auto window = windows.find(it->second.windowId);
        bool waiting = held.contains(it->second.windowId);
        if (window != windows.end()) {
            for (const SurfacePlacement &surface : window->second->surfaces) {
                const auto layer = layers.find(surface.surfaceId);
                waiting = waiting || layer == layers.end() || !layer->second.hasImage;
                // Destroyed but still listed (the scene not caught up): its replacement may not be listed yet.
                waiting = waiting || surface.surfaceId == it->first;
            }
        }
        if (window == windows.end() || !waiting || now - it->second.since > kLongest || !layers.contains(it->first)) {
            if (it->second.frames > 0) {
                static int told = 0;
                if (told++ < 20) {
                    qCInfo(lcXr).noquote() << "surface" << it->first << "gone from window" << it->second.windowId << "- its picture held"
                                           << it->second.frames << "frame(s) until"
                                           << (window == windows.end() ? "the window went" : waiting ? "the longest wait" : "the window's surfaces all had theirs");
                }
            }
            if (it->second.destroyed) {
                destroyLayer(it->first);
            }
            it = lingering.erase(it);
            continue;
        }
        // Shown in its window as it was, in its place among its surfaces (unless the window still lists it).
        std::vector<SurfacePlacement> &surfaces = window->second->surfaces;
        if (std::none_of(surfaces.begin(), surfaces.end(), [&](const SurfacePlacement &s) {
                return s.surfaceId == it->first;
            })) {
            surfaces.insert(surfaces.begin() + std::ptrdiff_t(std::min(it->second.order, surfaces.size())), it->second.placement);
        }
        ++it->second.frames;
        ++it;
    }
}

void XrCompositor::Impl::destroyLayer(uint64_t id)
{
    auto it = layers.find(id);
    if (it == layers.end()) {
        return;
    }
    SurfaceLayer &layer = it->second;
    spareSwapchain(layer);
    if (const auto pending = pendingSwapchains.find(&layer); pending != pendingSwapchains.end()) {
        orphanSwapchains.push_back(std::move(pending->second)); // (a spare once made)
        pendingSwapchains.erase(pending);
    }
    if (const auto pending = pendingPassImages.find(&layer); pending != pendingPassImages.end()) {
        orphanPassImages.push_back(std::move(pending->second)); // (freed once made)
        pendingPassImages.erase(pending);
    }
    // Off the frame thread (a 4K picture's images are hundreds of MB): nothing uses them any more (the copies are done).
    if (layer.staging != VK_NULL_HANDLE) {
        freeLater([device = device, staging = layer.staging, memory = layer.stagingMemory] {
            vkDestroyBuffer(device, staging, nullptr);
            vkFreeMemory(device, memory, nullptr);
        });
    }
    // Its pass image and its shared-memory picture kept a while for another layer (spareImages); an NV12 one's two
    // planes go.
    if (layer.sourceChroma == VK_NULL_HANDLE) {
        spareImage(false, layer.sourceFormat, layer.sourceWidth, layer.sourceHeight, layer.sourceImage, layer.sourceMemory);
    } else {
        freeImageLater(layer.sourceImage, layer.sourceMemory);
    }
    freeImageLater(layer.sourceChroma, layer.sourceChromaMemory);
    spareImage(true, layer.storage, layer.passWidth, layer.passHeight, layer.passImage, layer.passMemory);
    freeImageLater(layer.scaledImage, layer.scaledMemory);
    layers.erase(it);
    warned.erase(id);
    shmImagesGone.push_back(id); // its kept picture gone: a shm surface's next one carries all of it (told at the copies)
}

void XrCompositor::Impl::spareSwapchain(SurfaceLayer &layer)
{
    if (layer.swapchain == XR_NULL_HANDLE) {
        return;
    }
    spareSwapchains.push_back({layer.swapchain, std::move(layer.images), layer.format, layer.swapWidth, layer.swapHeight, Clock::now()});
    layer.swapchain = XR_NULL_HANDLE;
    layer.images.clear();
    // (Never destroyed here: a 4K swapchain's destroy holds the runtime 10-12 ms, a frame missed when a video's window
    // is replaced at a new size. pruneSpareSwapchains destroys them after the frame went out, when nothing plays, and
    // any burst past its hard limit.)
}

void XrCompositor::Impl::collectOrphanSwapchains(bool wait)
{
    for (auto it = orphanPassImages.begin(); it != orphanPassImages.end();) {
        if (!wait && it->made.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        const auto made = it->made.get();
        freeImageLater(made.first, made.second);
        it = orphanPassImages.erase(it);
    }
    for (auto it = orphanSwapchains.begin(); it != orphanSwapchains.end();) {
        if (!wait && it->made.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        MadeSwapchain m = it->made.get();
        if (m.ok) {
            spareSwapchains.push_back({m.swapchain, std::move(m.images), it->format, int(it->width), int(it->height), Clock::now()});
        }
        it = orphanSwapchains.erase(it);
    }
}

void XrCompositor::Impl::pruneSpareSwapchains(bool all)
{
    if (all) {
        // Shutdown: every swapchain still being made, made and kept, so all are destroyed below.
        for (auto &[layer, pending] : pendingSwapchains) {
            orphanSwapchains.push_back(std::move(pending));
        }
        pendingSwapchains.clear();
        for (auto &[layer, pending] : pendingPassImages) {
            orphanPassImages.push_back(std::move(pending));
        }
        pendingPassImages.clear();
    }
    collectOrphanSwapchains(all);
    // While a video plays, a swapchain is destroyed only past a hard limit (its destroy holds the runtime 10-12 ms, a
    // picture repeated): spares wait for a quiet moment.
    if (!all) {
        bool playing = false;
        for (const auto &[surface, pictures] : surfacePictures) {
            playing = playing || pictures.size() >= 30; // 15 a second or more: a video's
        }
        double held = 0.0;
        for (const SpareSwapchain &spare : spareSwapchains) {
            held += spare.megabytes();
        }
        if (playing && spareSwapchains.size() <= 3 * kSpareSwapchains && held <= 3.0 * kSpareMegabytes) {
            return;
        }
    }
    // The spare images: all of them, or the oldest past its time or over the limit (one a frame).
    double imageMegabytes = 0.0;
    for (const SpareImage &spare : spareImages) {
        imageMegabytes += spare.megabytes();
    }
    if (!spareImages.empty()
        && (all || imageMegabytes > kSpareImageMegabytes || Clock::now() - spareImages.front().since >= kSpareImagesKept)) {
        for (auto it = spareImages.begin(); it != spareImages.end() && (it == spareImages.begin() || all); ++it) {
            freeImageLater(it->image, it->memory);
        }
        spareImages.erase(spareImages.begin(), all ? spareImages.end() : spareImages.begin() + 1);
    }
    if (all) {
        for (const SpareSwapchain &spare : spareSwapchains) {
            xrDestroySwapchain(spare.swapchain);
        }
        spareSwapchains.clear();
        return;
    }
    if (spareSwapchains.empty()) {
        return;
    }
    double megabytes = 0.0;
    for (const SpareSwapchain &spare : spareSwapchains) {
        megabytes += spare.megabytes();
    }
    // Over the limits: the oldest; else the first past its time (small ones are kept much longer).
    auto gone = spareSwapchains.end();
    if (spareSwapchains.size() > kSpareSwapchains || megabytes > kSpareMegabytes) {
        gone = spareSwapchains.begin();
    } else {
        const Clock::time_point now = Clock::now();
        gone = std::find_if(spareSwapchains.begin(), spareSwapchains.end(), [now](const SpareSwapchain &spare) {
            return now - spare.since >= spare.kept();
        });
    }
    if (gone != spareSwapchains.end()) {
        xrDestroySwapchain(gone->swapchain);
        spareSwapchains.erase(gone);
    }
}

void XrCompositor::Impl::shutdown()
{
    liveRoom.reset(); // a live room's source stops now (a camera is told before Rift Home ends)
    if (liveMeasuring.valid()) {
        liveMeasuring.wait();
    }
    if (liveMeasureDirty) {
        saveLiveMeasures(); // what was measured of its camera, for next time
    }
    screenshotPool->waitForDone();
    if (device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device);
    }
    for (auto &[windowId, w] : video3dWindows) {
        freeEyes(w);
        for (auto &slot : w.probeSlots) {
            freeHostBuffer(slot.buffer);
            slot = {};
        }
        freeHostBuffer(w.shift);
        endWorker(std::move(w.worker));
    }
    video3dWindows.clear();
    freeHostBuffer(dumpLeft);
    freeHostBuffer(dumpRight);
    for (std::future<void> &ending : endingWorkers) {
        ending.wait(); // (TensorRT building its engine: until it is done)
    }
    endingWorkers.clear();
    while (!layers.empty()) {
        destroyLayer(layers.begin()->first);
    }
    importer.reset(); // its thread ends (the bridge no longer asks: XrCompositor::run); its uncollected imports freed
    for (const auto &[id, imported] : importCache) {
        dropImport(imported, nullptr);
    }
    importCache.clear();
    failedImports.clear();
    pruneSpareSwapchains(true);
    saveLayout(true);
    input.destroy();
    if (space != XR_NULL_HANDLE) {
        xrDestroySpace(space);
    }
    if (viewSpace != XR_NULL_HANDLE) {
        xrDestroySpace(viewSpace);
    }
    runtimeApps.reset(); // its thread ends first
    destroyControllerLayer();
    destroySceneLayer();
    if (session != XR_NULL_HANDLE) {
        xrDestroySession(session);
    }
    if (device != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(device, descriptorPool, nullptr);
        vkDestroyDescriptorPool(device, eyeDescriptorPool, nullptr);
        for (VkImageView v : eyeViews) {
            vkDestroyImageView(device, v, nullptr);
        }
        for (BurstCapture &burst : burstsPending) { // (the device is idle by now)
            for (BurstPart &part : burst.parts) {
                freeHostBuffer(part.buffer);
            }
        }
        burstsPending.clear();
        if (video3dRecorder) {
            video3dRecorder->flush(); // every buffer handed to it written and handed back
        }
        for (HostBuffer &buffer : burstReturns->written) {
            freeHostBuffer(buffer);
        }
        burstReturns->written.clear();
        vkDestroyPipeline(device, pipelineRgba8, nullptr);
        vkDestroyPipeline(device, pipelineRgba16f, nullptr);
        vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
        vkDestroyPipeline(device, downsampleRgba8, nullptr);
        vkDestroyPipeline(device, downsampleRgba16f, nullptr);
        vkDestroyPipelineLayout(device, downsamplePipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(device, downsampleSetLayout, nullptr);
        for (VkPipeline video3d : {probeRgba8, probeRgba16f, warpRgba8, warpRgba16f}) {
            vkDestroyPipeline(device, video3d, nullptr);
        }
        vkDestroyPipelineLayout(device, probePipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(device, probeSetLayout, nullptr);
        vkDestroyPipelineLayout(device, warpPipelineLayout, nullptr);
        vkDestroyDescriptorSetLayout(device, warpSetLayout, nullptr);
        vkDestroyBuffer(device, warpDebugNone, nullptr);
        vkFreeMemory(device, warpDebugNoneMemory, nullptr);
        vkDestroySampler(device, sampler, nullptr);
        vkDestroySampler(device, chromaSampler, nullptr);
        vkDestroyFence(device, fence, nullptr);
        vkDestroyFence(device, eyeFence, nullptr);
        if (eyeQueries != VK_NULL_HANDLE) {
            vkDestroyQueryPool(device, eyeQueries, nullptr);
        }
        vkDestroyCommandPool(device, pool, nullptr);
        vkDestroyDevice(device, nullptr);
    }
    if (vkInstance != VK_NULL_HANDLE) {
        vkDestroyInstance(vkInstance, nullptr);
    }
    if (instance != XR_NULL_HANDLE) {
        xrDestroyInstance(instance);
    }
    const Options kept = options;
    *this = Impl();
    options = kept;
}

void XrCompositor::Impl::pollEvents(bool &exit)
{
    XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(instance, &event) == XR_SUCCESS) {
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto *changed = reinterpret_cast<const XrEventDataSessionStateChanged *>(&event);
            qCInfo(lcXr) << "session" << stateName(changed->state) << "(runtime time" << changed->time / 1000000 << "ms)";
            focused = changed->state == XR_SESSION_STATE_FOCUSED;
            switch (changed->state) {
            case XR_SESSION_STATE_READY: {
                XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                running = check(xrBeginSession(session, &begin), "xrBeginSession");
                if (running && !sessionStart) {
                    sessionStart = Clock::now();
                }
                break;
            }
            case XR_SESSION_STATE_STOPPING:
                xrEndSession(session);
                running = false;
                break;
            case XR_SESSION_STATE_EXITING:
            case XR_SESSION_STATE_LOSS_PENDING:
                exit = true;
                break;
            default:
                break;
            }
        } else if (event.type == XR_TYPE_EVENT_DATA_USER_PRESENCE_CHANGED_EXT) {
            const bool worn = reinterpret_cast<const XrEventDataUserPresenceChangedEXT *>(&event)->isUserPresent;
            everWorn |= worn;
            qCInfo(lcXr) << (worn ? "the headset is worn" : "the headset is not worn");
        } else if (event.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            exit = true;
        } else if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            // Recentering moves LOCAL to the user: the arrangement is re-expressed around the new origin, straight in
            // front (visionOS's recentre). RiftLinux's runtime sends this without the pose (pose_valid false).
            // Pinned windows stay in the room: the recentre's movement comes from the jump in the located head
            // poses around it (the runtime moves LOCAL before it sends this), worked out a few frames later.
            const auto *change = reinterpret_cast<const XrEventDataReferenceSpaceChangePending *>(&event);
            if (change->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL) {
                recentreFrames = 3;
            }
        }
        event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

bool XrCompositor::Impl::swapchainFits(const SurfaceLayer &layer, VkFormat format, int width, int height) const
{
    const int factor = layer.level == Spatial::Sharpness::kUpLevel ? 2 : 1;
    const int needWidth = width * factor;
    const int needHeight = height * factor;
    // Not much bigger than needed (a window made smaller gets a smaller one), but always one made for this size (a few
    // pixels' surface gets 16 x 16: else a new one for every buffer).
    return layer.swapchain != XR_NULL_HANDLE && layer.format == format && layer.swapWidth >= needWidth && layer.swapHeight >= needHeight
        && double(layer.swapWidth) * layer.swapHeight <= std::max(2.25 * double(needWidth) * needHeight, double(roomySwapchainSide(needWidth)) * roomySwapchainSide(needHeight));
}

bool XrCompositor::Impl::ensureSwapchain(SurfaceLayer &layer, const Target &target, int width, int height, int passWidth, int passHeight, bool apart)
{
    swapchainPending = false;
    // The pass image: the full-size picture (width x height) in its top-left part, made for the whole buffer
    // (passWidth x passHeight: a crop of it changes size frame by frame while a video scrolls out of its page). Kept while
    // only the swapchain changes, or the picture still fits it.
    passWidth = std::max(passWidth, width);
    passHeight = std::max(passHeight, height);
    const bool passOk = layer.passImage != VK_NULL_HANDLE && layer.storage == target.storage && layer.passWidth >= width && layer.passHeight >= height
        && (layer.passWidth == passWidth || passWidth == width) && (layer.passHeight == passHeight || passHeight == height)
        && double(layer.passWidth) * layer.passHeight <= 2.25 * double(passWidth) * passHeight;
    if (passOk && (layer.width != width || layer.height != height)) {
        layer.width = width; // (another crop: its filtered copies follow)
        layer.height = height;
    }
    if (!passOk) {
        // (Not in this frame's copies yet; the last frame's are done.)
        freeImageLater(layer.passImage, layer.passMemory);
        layer.passImage = VK_NULL_HANDLE;
        layer.passMemory = VK_NULL_HANDLE;
        freeImageLater(layer.scaledImage, layer.scaledMemory);
        layer.scaledImage = VK_NULL_HANDLE;
        layer.scaledMemory = VK_NULL_HANDLE;
        layer.hasImage = false;
        layer.shownWidth = layer.shownHeight = 0;
        // A spare one first (larger only when the whole picture shows: a crop's pass image is the buffer's size). A new
        // layer's made off the frame thread (a 4K one's memory took 10 ms), as its swapchain: shown once both are made.
        if (!takeSpareImage(true, target.storage, passWidth, passHeight, passWidth == width && passHeight == height, layer.passImage, layer.passMemory)) {
            if (apart && layer.swapchain == XR_NULL_HANDLE) {
                auto pending = pendingPassImages.find(&layer);
                if (pending != pendingPassImages.end()
                    && (pending->second.storage != target.storage || pending->second.width != passWidth || pending->second.height != passHeight)) {
                    orphanPassImages.push_back(std::move(pending->second));
                    pendingPassImages.erase(pending);
                    pending = pendingPassImages.end();
                }
                if (pending == pendingPassImages.end()) {
                    PendingPassImage p;
                    p.storage = target.storage;
                    p.width = passWidth;
                    p.height = passHeight;
                    p.made = std::async(std::launch::async, [this, storage = target.storage, passWidth, passHeight] {
                        std::pair<VkImage, VkDeviceMemory> made{VK_NULL_HANDLE, VK_NULL_HANDLE};
                        // (createImageNow: no frame statistics touched from this thread.)
                        if (!createImageNow(storage, passWidth, passHeight, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, made.first,
                                            made.second)) {
                            made = {VK_NULL_HANDLE, VK_NULL_HANDLE};
                        }
                        return made;
                    });
                    pendingPassImages.emplace(&layer, std::move(p));
                    swapchainPending = true;
                    return false;
                }
                if (pending->second.made.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                    swapchainPending = true;
                    return false;
                }
                const auto made = pending->second.made.get();
                pendingPassImages.erase(pending);
                if (made.first == VK_NULL_HANDLE) {
                    qCWarning(lcXr) << "window pass image not created:" << int(target.storage) << passWidth << "x" << passHeight;
                    return false;
                }
                layer.passImage = made.first;
                layer.passMemory = made.second;
            } else if (!createImage(target.storage, passWidth, passHeight, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                    layer.passImage, layer.passMemory)) {
                qCWarning(lcXr) << "window pass image not created:" << int(target.storage) << passWidth << "x" << passHeight;
                return false;
            }
        }
        layer.storage = target.storage;
        layer.passWidth = passWidth;
        layer.passHeight = passHeight;
        layer.width = width;
        layer.height = height;
    }
    // The swapchain: the buffer's size, twice it while the layer shows its enlarged copy. Made a little bigger than that
    // and kept while the picture still fits (its top-left part shown, shownRect): a new swapchain costs the runtime 1-11
    // ms, and frames with several (a window scaled, Home's art changing size) dropped frames.
    const int factor = layer.level == Spatial::Sharpness::kUpLevel ? 2 : 1;
    const VkFormat format = target.swapchain;
    const int needWidth = width * factor;
    const int needHeight = height * factor;
    if (swapchainFits(layer, format, width, height)) {
        return true;
    }
    spareSwapchain(layer); // a size it may take again (a window resized back), or another layer's
    // A spare that takes the picture as swapchainFits() would: no new swapchain (newest first).
    for (auto spare = spareSwapchains.rbegin(); spare != spareSwapchains.rend(); ++spare) {
        if (spare->format == format && spare->width >= needWidth && spare->height >= needHeight
            && double(spare->width) * spare->height <= std::max(2.25 * double(needWidth) * needHeight, double(roomySwapchainSide(needWidth)) * roomySwapchainSide(needHeight))) {
            layer.swapchain = spare->swapchain;
            layer.images = std::move(spare->images);
            layer.format = spare->format;
            layer.swapWidth = spare->width;
            layer.swapHeight = spare->height;
            spareSwapchains.erase(std::next(spare).base());
            ++swapchainsReused;
            return true;
        }
    }
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = format;
    ci.sampleCount = 1;
    ci.width = uint32_t(roomySwapchainSide(needWidth));
    ci.height = uint32_t(roomySwapchainSide(needHeight));
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    // A new video's layer (nothing of it shown yet): its swapchain made on another thread, shown from the frame it is
    // ready (other layers' clients may send one picture only: made at once).
    if (apart && layer.swapchain == XR_NULL_HANDLE) {
        auto pending = pendingSwapchains.find(&layer);
        if (pending != pendingSwapchains.end() && (pending->second.format != format || pending->second.width != ci.width || pending->second.height != ci.height)) {
            orphanSwapchains.push_back(std::move(pending->second)); // (another size meanwhile: a spare when ready)
            pendingSwapchains.erase(pending);
            pending = pendingSwapchains.end();
        }
        if (pending == pendingSwapchains.end()) {
            PendingSwapchain p;
            p.format = format;
            p.width = ci.width;
            p.height = ci.height;
            p.made = std::async(std::launch::async, [session = session, ci] {
                MadeSwapchain m;
                const Clock::time_point start = Clock::now();
                m.ok = XR_SUCCEEDED(xrCreateSwapchain(session, &ci, &m.swapchain));
                if (m.ok) {
                    uint32_t count = 0;
                    xrEnumerateSwapchainImages(m.swapchain, 0, &count, nullptr);
                    std::vector<XrSwapchainImageVulkan2KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
                    xrEnumerateSwapchainImages(m.swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(images.data()));
                    for (const XrSwapchainImageVulkan2KHR &image : images) {
                        m.images.push_back(image.image);
                    }
                }
                m.ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
                return m;
            });
            pendingSwapchains.emplace(&layer, std::move(p));
            swapchainPending = true;
            return false; // (its buffer kept for the next frame)
        }
        if (pending->second.made.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            swapchainPending = true;
            return false;
        }
        MadeSwapchain m = pending->second.made.get();
        pendingSwapchains.erase(pending);
        swapchainTime.add(m.ms);
        ++swapchainCount;
        if (!m.ok) {
            check(XR_ERROR_RUNTIME_FAILURE, "xrCreateSwapchain (made apart)");
            return false;
        }
        layer.swapchain = m.swapchain;
        layer.images = std::move(m.images);
        layer.format = format;
        layer.swapWidth = int(ci.width);
        layer.swapHeight = int(ci.height);
        return true;
    }
    const Clock::time_point creating = Clock::now();
    const bool created = check(xrCreateSwapchain(session, &ci, &layer.swapchain), "xrCreateSwapchain");
    swapchainTime.add(std::chrono::duration<double, std::milli>(Clock::now() - creating).count());
    ++swapchainCount;
    static const bool logSwapchains = qEnvironmentVariableIsSet("RIFT_HOME_LOG_SWAPCHAINS");
    if (logSwapchains) {
        qCInfo(lcXr).noquote() << "swapchain made:" << ci.width << "x" << ci.height << "for" << width << "x" << height << "level" << layer.level << "want"
                               << layer.wantLevel << "format" << int(format) << "layer" << &layer;
    }
    if (!created) {
        layer.swapchain = XR_NULL_HANDLE;
        return false;
    }
    uint32_t count = 0;
    xrEnumerateSwapchainImages(layer.swapchain, 0, &count, nullptr);
    std::vector<XrSwapchainImageVulkan2KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
    xrEnumerateSwapchainImages(layer.swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(images.data()));
    for (const XrSwapchainImageVulkan2KHR &image : images) {
        layer.images.push_back(image.image);
    }
    layer.format = format;
    layer.swapWidth = int(ci.width);
    layer.swapHeight = int(ci.height);
    return true;
}

void XrCompositor::Impl::createControllerLayer()
{
    // Rift Home's own models, one a hand (their buttons and grips differ): the first folder that has both.
    testControllers = qEnvironmentVariableIntValue("RIFT_HOME_TEST_CONTROLLERS") == 1;
    if (qEnvironmentVariable("RIFT_HOME_CONTROLLERS") == QLatin1String("0")) {
        return;
    }
    std::optional<ControllerMesh> right, left;
    QString from;
    for (const QString &dir : options.controllerModelDirs) {
        const QString r = QDir(dir).filePath(QStringLiteral("ControllerRight.glb"));
        const QString l = QDir(dir).filePath(QStringLiteral("ControllerLeft.glb"));
        if (QFileInfo::exists(r) && QFileInfo::exists(l)) {
            right = loadControllerModel(r);
            left = loadControllerModel(l);
            from = dir;
            break;
        }
    }
    if (!right || !left) {
        qCInfo(lcXr).noquote() << "controllers: no models (ControllerLeft.glb and ControllerRight.glb) in"
                               << options.controllerModelDirs.join(QStringLiteral(", ")) << "- only the rays are drawn";
        return;
    }
    qCInfo(lcXr).noquote() << "controllers: models from" << from << "| right:" << right->summary << "| left:" << left->summary;
    uint32_t count = 0;
    xrEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &count, nullptr);
    std::vector<XrViewConfigurationView> views(count, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xrEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, count, &count, views.data());
    if (count < 2) {
        qCWarning(lcXr) << "controllers: not drawn (no stereo view configuration)";
        return;
    }
    auto layer = std::make_shared<ControllerLayer>();
    // Most of the eye's resolution: the models are small and 4x multisampled.
    layer->width = std::max(256u, uint32_t(float(views[0].recommendedImageRectWidth) * 0.8f));
    layer->height = std::max(256u, uint32_t(float(views[0].recommendedImageRectHeight) * 0.8f));
    // 8-bit sRGB like every other layer of Rift Home's (with the controllers in an HDR layer the whole
    // picture looked pixelated, its screen door far stronger and it bounced: the runtime maps a frame with an HDR layer
    // differently). RIFT_HOME_CONTROLLERS_HDR=1: linear float with highlights past white, for trying.
    layer->hdr = qEnvironmentVariableIntValue("RIFT_HOME_CONTROLLERS_HDR") == 1 && hdrExtension
        && swapchainFormats.contains(VK_FORMAT_R16G16B16A16_SFLOAT);
    const VkFormat format = layer->hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_SRGB;
    for (int eye = 0; eye < 2; ++eye) {
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        ci.format = format;
        ci.sampleCount = 1;
        ci.width = layer->width;
        ci.height = layer->height;
        ci.faceCount = 1;
        ci.arraySize = 1;
        ci.mipCount = 1;
        if (!check(xrCreateSwapchain(session, &ci, &layer->swapchains[eye]), "xrCreateSwapchain (controllers)")) {
            layer->swapchains[eye] = XR_NULL_HANDLE;
            controllerLayer = layer;
            destroyControllerLayer();
            return;
        }
        uint32_t images = 0;
        xrEnumerateSwapchainImages(layer->swapchains[eye], 0, &images, nullptr);
        std::vector<XrSwapchainImageVulkan2KHR> list(images, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
        xrEnumerateSwapchainImages(layer->swapchains[eye], images, &images, reinterpret_cast<XrSwapchainImageBaseHeader *>(list.data()));
        for (const XrSwapchainImageVulkan2KHR &image : list) {
            layer->images[eye].push_back(image.image);
        }
    }
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(device, &cbai, &layer->cmd);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(device, &fci, nullptr, &layer->fence);
    controllerLayer = layer;
    if (!layer->renderer.init(physical, device, format, layer->width, layer->height, layer->images, *right, *left)) {
        destroyControllerLayer();
        return;
    }
    qCInfo(lcXr).noquote() << "controllers:" << (layer->hdr ? "HDR (16-bit float, linear light)" : "SDR (8-bit sRGB)") << "layer";
}

void XrCompositor::Impl::createSceneLayer()
{
    if (!roomScene) {
        return;
    }
    uint32_t count = 0;
    xrEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &count, nullptr);
    std::vector<XrViewConfigurationView> views(count, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xrEnumerateViewConfigurationViews(instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, count, &count, views.data());
    if (count < 2) {
        qCWarning(lcXr) << "room scene: not drawn (no stereo view configuration)";
        return;
    }
    auto layer = std::make_shared<SceneLayer>();
    // The eyes' full resolution: the scene fills the view (8-bit sRGB, as the controllers': an HDR projection layer
    // changes how the runtime maps the whole frame).
    layer->width = views[0].recommendedImageRectWidth;
    layer->height = views[0].recommendedImageRectHeight;
    const VkFormat format = VK_FORMAT_R8G8B8A8_SRGB;
    for (int eye = 0; eye < 2; ++eye) {
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        ci.format = format;
        ci.sampleCount = 1;
        ci.width = layer->width;
        ci.height = layer->height;
        ci.faceCount = 1;
        ci.arraySize = 1;
        ci.mipCount = 1;
        if (!check(xrCreateSwapchain(session, &ci, &layer->swapchains[eye]), "xrCreateSwapchain (room scene)")) {
            layer->swapchains[eye] = XR_NULL_HANDLE;
            sceneLayer = layer;
            destroySceneLayer();
            return;
        }
        uint32_t images = 0;
        xrEnumerateSwapchainImages(layer->swapchains[eye], 0, &images, nullptr);
        std::vector<XrSwapchainImageVulkan2KHR> list(images, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
        xrEnumerateSwapchainImages(layer->swapchains[eye], images, &images, reinterpret_cast<XrSwapchainImageBaseHeader *>(list.data()));
        for (const XrSwapchainImageVulkan2KHR &image : list) {
            layer->images[eye].push_back(image.image);
        }
    }
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(device, &cbai, &layer->cmd);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vkCreateFence(device, &fci, nullptr, &layer->fence);
    sceneLayer = layer;
    const Clock::time_point uploading = Clock::now();
    if (!layer->renderer.init(physical, device, queue, pool, format, layer->width, layer->height, layer->images, *roomScene)) {
        destroySceneLayer();
        return;
    }
    qCInfo(lcXr).noquote() << QStringLiteral("room scene: on the GPU in %1 ms").arg(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - uploading).count());
}

void XrCompositor::Impl::destroySceneLayer()
{
    if (!sceneLayer) {
        return;
    }
    if (sceneLayer->submitted) {
        vkWaitForFences(device, 1, &sceneLayer->fence, VK_TRUE, 1'000'000'000ull);
    }
    sceneLayer->renderer.destroy();
    if (sceneLayer->fence != VK_NULL_HANDLE) {
        vkDestroyFence(device, sceneLayer->fence, nullptr);
    }
    if (sceneLayer->cmd != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(device, pool, 1, &sceneLayer->cmd);
    }
    for (XrSwapchain swapchain : sceneLayer->swapchains) {
        if (swapchain != XR_NULL_HANDLE) {
            xrDestroySwapchain(swapchain);
        }
    }
    sceneLayer.reset();
}

void XrCompositor::Impl::destroyControllerLayer()
{
    if (!controllerLayer) {
        return;
    }
    controllerLayer->renderer.destroy();
    if (controllerLayer->fence != VK_NULL_HANDLE) {
        vkDestroyFence(device, controllerLayer->fence, nullptr);
    }
    if (controllerLayer->cmd != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(device, pool, 1, &controllerLayer->cmd);
    }
    for (XrSwapchain swapchain : controllerLayer->swapchains) {
        if (swapchain != XR_NULL_HANDLE) {
            xrDestroySwapchain(swapchain);
        }
    }
    controllerLayer.reset();
}

bool XrCompositor::Impl::createWindowPass()
{
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    vkCreateSampler(device, &sci, nullptr, &sampler);
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    vkCreateSampler(device, &sci, nullptr, &chromaSampler);

    const VkDescriptorSetLayoutBinding bindings[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}, // P010's chroma (else the source)
    };
    VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dsl.bindingCount = 3;
    dsl.pBindings = bindings;
    vkCreateDescriptorSetLayout(device, &dsl, nullptr, &setLayout);
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PassParams)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &range;
    vkCreatePipelineLayout(device, &plci, nullptr, &pipelineLayout);

    const auto pipeline = [&](const uint32_t *code, size_t bytes, VkPipeline &out, VkPipelineLayout layout) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = bytes;
        smci.pCode = code;
        VkShaderModule module = VK_NULL_HANDLE;
        if (vkCreateShaderModule(device, &smci, nullptr, &module) != VK_SUCCESS) {
            return false;
        }
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = module;
        cpci.stage.pName = "main";
        cpci.layout = layout;
        const VkResult r = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &out);
        vkDestroyShaderModule(device, module, nullptr);
        return r == VK_SUCCESS;
    };
    if (!pipeline(kWindowPassRgba8, sizeof(kWindowPassRgba8), pipelineRgba8, pipelineLayout)
        || !pipeline(kWindowPassRgba16f, sizeof(kWindowPassRgba16f), pipelineRgba16f, pipelineLayout)) {
        qCWarning(lcXr) << "window pass pipelines not created";
        return false;
    }

    // The resample pass: the full-size image in, the smaller or enlarged copy out, both storage images.
    const VkDescriptorSetLayoutBinding downsampleBindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    dsl.bindingCount = 2; // (it was left at the window pass's 3: a binding read from beyond this array)
    dsl.pBindings = downsampleBindings;
    vkCreateDescriptorSetLayout(device, &dsl, nullptr, &downsampleSetLayout);
    const VkPushConstantRange downsampleRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DownsampleParams)};
    plci.pSetLayouts = &downsampleSetLayout;
    plci.pPushConstantRanges = &downsampleRange;
    vkCreatePipelineLayout(device, &plci, nullptr, &downsamplePipelineLayout);
    if (!pipeline(kDownsampleRgba8, sizeof(kDownsampleRgba8), downsampleRgba8, downsamplePipelineLayout)
        || !pipeline(kDownsampleRgba16f, sizeof(kDownsampleRgba16f), downsampleRgba16f, downsamplePipelineLayout)) {
        qCWarning(lcXr) << "downsample pipelines not created: far windows are not filtered";
        sharpOff = true;
    }
    // A window's 3D: the probe (its picture in, a buffer out) and the warp (its picture and the shift in, the right
    // eye's picture out).
    const VkDescriptorSetLayoutBinding probeBindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    dsl.bindingCount = 2;
    dsl.pBindings = probeBindings;
    vkCreateDescriptorSetLayout(device, &dsl, nullptr, &probeSetLayout);
    const VkPushConstantRange probeRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ProbeParams)};
    plci.pSetLayouts = &probeSetLayout;
    plci.pPushConstantRanges = &probeRange;
    vkCreatePipelineLayout(device, &plci, nullptr, &probePipelineLayout);
    const VkDescriptorSetLayoutBinding warpBindings[3] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    dsl.bindingCount = 3;
    dsl.pBindings = warpBindings;
    vkCreateDescriptorSetLayout(device, &dsl, nullptr, &warpSetLayout);
    const VkPushConstantRange warpRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ClassicWarpParams)};
    plci.pSetLayouts = &warpSetLayout;
    plci.pPushConstantRanges = &warpRange;
    vkCreatePipelineLayout(device, &plci, nullptr, &warpPipelineLayout);
    video3dPipelines = pipeline(kVideo3dProbeRgba8, sizeof(kVideo3dProbeRgba8), probeRgba8, probePipelineLayout)
        && pipeline(kVideo3dProbeRgba16f, sizeof(kVideo3dProbeRgba16f), probeRgba16f, probePipelineLayout)
        && pipeline(kVideo3dWarpRgba8, sizeof(kVideo3dWarpRgba8), warpRgba8, warpPipelineLayout)
        && pipeline(kVideo3dWarpRgba16f, sizeof(kVideo3dWarpRgba16f), warpRgba16f, warpPipelineLayout);
    if (!video3dPipelines) {
        qCWarning(lcXr) << "3D video pipelines not created: windows show no 3D";
    }
    if (qEnvironmentVariableIsSet("RIFT_HOME_SHARP") && qEnvironmentVariableIntValue("RIFT_HOME_SHARP") == 0) {
        sharpOff = true;
    }
    if (const float factor = qEnvironmentVariable("RIFT_HOME_SHARP_FACTOR").toFloat(); factor > 0.0f) {
        sharpFactor = factor;
    }

    // A window pass and a downsample pass a copy (the window pass alone for most).
    const VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 512},
                                           {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 768},
                                           {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64}}; // 3D video's probes and shifts
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 512;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = sizes;
    if (vkCreateDescriptorPool(device, &dpci, nullptr, &descriptorPool) != VK_SUCCESS) {
        return false;
    }
    // Windows' 3D eyes (waitEyeWork): a warp set and a resample set an eye.
    const VkDescriptorPoolSize eyeSizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 128}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 128}};
    VkDescriptorPoolCreateInfo eyePool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    eyePool.maxSets = 64;
    eyePool.poolSizeCount = 2;
    eyePool.pPoolSizes = eyeSizes;
    return vkCreateDescriptorPool(device, &eyePool, nullptr, &eyeDescriptorPool) == VK_SUCCESS;
}

VkImageView XrCompositor::Impl::view(VkImage image, VkFormat format, VkImageUsageFlags usage)
{
    VkImageViewUsageCreateInfo usageInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    usageInfo.usage = usage;
    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.pNext = &usageInfo;
    ivci.image = image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView v = VK_NULL_HANDLE;
    if (vkCreateImageView(device, &ivci, nullptr, &v) == VK_SUCCESS) {
        frameViews.push_back(v);
    }
    return v;
}

void XrCompositor::Impl::barrier(VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags srcAccess,
                                 VkAccessFlags dstAccess, uint32_t srcFamily, uint32_t dstFamily)
{
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = srcFamily;
    b.dstQueueFamilyIndex = dstFamily;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}

bool XrCompositor::Impl::createImage(VkFormat format, int width, int height, VkImageUsageFlags usage, VkImage &image,
                                     VkDeviceMemory &memory)
{
    // Timed: each is an allocation of its own (a window opening in a long session set up a dozen layers in a frame).
    const Clock::time_point start = Clock::now();
    const bool made = createImageNow(format, width, height, usage, image, memory);
    frameImageMs += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    ++imagesMade;
    return made;
}

bool XrCompositor::Impl::createImageNow(VkFormat format, int width, int height, VkImageUsageFlags usage, VkImage &image,
                                        VkDeviceMemory &memory)
{
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {uint32_t(width), uint32_t(height), 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(device, &ici, nullptr, &image) != VK_SUCCESS) {
        image = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device, image, &requirements);
    const int32_t type = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = requirements.size;
    mai.memoryTypeIndex = uint32_t(type);
    if (type < 0 || vkAllocateMemory(device, &mai, nullptr, &memory) != VK_SUCCESS) {
        vkDestroyImage(device, image, nullptr);
        image = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
        return false;
    }
    vkBindImageMemory(device, image, memory, 0);
    return true;
}

bool XrCompositor::Impl::importDmabuf(const BufferHandoff &buffer, VkFormat format, int firstPlane, int planes, int width,
                                      int height, VkImage &image, VkDeviceMemory &memory)
{
    image = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
    if (!dmabufImport || buffer.planes.empty()) {
        return false;
    }
    // One memory object for the planes imported: they must be the same dmabuf. (P010 from a VA-API decoder comes as two
    // dmabufs, one a plane: each plane is imported by itself.)
    const int last = planes < 0 ? int(buffer.planes.size()) : std::min(int(buffer.planes.size()), firstPlane + planes);
    if (firstPlane < 0 || firstPlane >= last) {
        return false;
    }
    const int memoryFd = buffer.planes[size_t(firstPlane)].fd;
    struct stat first{};
    fstat(memoryFd, &first);
    for (int i = firstPlane; i < last; ++i) {
        struct stat st{};
        fstat(buffer.planes[size_t(i)].fd, &st);
        if (st.st_ino != first.st_ino) {
            qCWarning(lcXr) << "dmabuf with planes in separate buffers: not imported";
            return false;
        }
    }

    std::vector<VkSubresourceLayout> layouts;
    for (int i = firstPlane; i < last; ++i) {
        layouts.push_back({buffer.planes[size_t(i)].offset, 0, buffer.planes[size_t(i)].stride, 0, 0});
    }
    if (layouts.empty()) {
        return false;
    }
    VkImageDrmFormatModifierExplicitCreateInfoEXT modifier{VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT};
    modifier.drmFormatModifier = buffer.planes[size_t(firstPlane)].modifier; // the planes imported share it (checked by the client's layout)
    modifier.drmFormatModifierPlaneCount = uint32_t(layouts.size());
    modifier.pPlaneLayouts = layouts.data();
    VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    external.pNext = &modifier;
    external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.pNext = &external;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {uint32_t(width > 0 ? width : buffer.width), uint32_t(height > 0 ? height : buffer.height), 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage source = VK_NULL_HANDLE;
    VkResult r = vkCreateImage(device, &ici, nullptr, &source);
    if (r != VK_SUCCESS) {
        qCWarning(lcXr) << "dmabuf image:" << r << Graphics::drmFormatName(buffer.drmFormat) << Qt::hex << buffer.modifier;
        return false;
    }
    VkMemoryFdPropertiesKHR fdProperties{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    getMemoryFdProperties(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, memoryFd, &fdProperties);
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device, source, &requirements);
    const int32_t type = memoryType(requirements.memoryTypeBits & fdProperties.memoryTypeBits, 0);
    const int fd = fcntl(memoryFd, F_DUPFD_CLOEXEC, 0); // Vulkan owns it once imported
    if (type < 0 || fd < 0) {
        if (fd >= 0) {
            ::close(fd);
        }
        vkDestroyImage(device, source, nullptr);
        qCWarning(lcXr) << "dmabuf: no memory type to import into";
        return false;
    }
    VkImportMemoryFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    import.fd = fd;
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.pNext = &import;
    dedicated.image = source;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &dedicated;
    mai.allocationSize = requirements.size;
    mai.memoryTypeIndex = uint32_t(type);
    VkDeviceMemory imported = VK_NULL_HANDLE;
    r = vkAllocateMemory(device, &mai, nullptr, &imported);
    if (r != VK_SUCCESS) {
        ::close(fd);
        vkDestroyImage(device, source, nullptr);
        qCWarning(lcXr) << "dmabuf import:" << r;
        return false;
    }
    vkBindImageMemory(device, source, imported, 0);
    image = source;
    memory = imported;
    return true;
}

std::optional<ImportedBuffer> XrCompositor::Impl::importBuffer(const BufferHandoff &buffer, VkFormat first, bool yuv)
{
    // P010 or NV12 (HDR or SDR video from Firefox's VA-API decoder): luma, and the chroma plane half the size each way.
    ImportedBuffer imported;
    if (!importDmabuf(buffer, first, 0, yuv ? 1 : -1, 0, 0, imported.image, imported.memory)) {
        return std::nullopt;
    }
    if (yuv && !importDmabuf(buffer, chromaFormat(buffer.drmFormat), 1, 1, (buffer.width + 1) / 2, (buffer.height + 1) / 2, imported.chroma,
                             imported.chromaMemory)) {
        destroyImportNow(device, imported); // (any thread)
        return std::nullopt;
    }
    imported.format = first;
    imported.used = Clock::now();
    return imported;
}

bool XrCompositor::Impl::dmabufSources(const BufferHandoff &buffer, VkFormat format, bool yuv,
                                       std::vector<std::pair<VkImage, VkDeviceMemory>> &imports, VkImage &source, VkImage &chroma)
{
    source = chroma = VK_NULL_HANDLE;
    const VkFormat first = yuv ? lumaFormat(buffer.drmFormat) : format;
    const auto importNow = [&]() {
        const Clock::time_point start = Clock::now();
        std::optional<ImportedBuffer> imported = importBuffer(buffer, first, yuv);
        frameImportMs += std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        return imported;
    };
    const std::string key = importKey(buffer, first, yuv);
    if (key.empty()) {
        const std::optional<ImportedBuffer> once = importNow();
        if (!once) {
            return false;
        }
        dropImport(*once, &imports); // with the frame's copies
        source = once->image;
        chroma = once->chroma;
        return true;
    }
    auto it = importCache.find(key); // (the key has the formats it is shown with: another way is another import)
    if (it == importCache.end()) {
        const std::optional<ImportedBuffer> fresh = importNow();
        if (!fresh) {
            return false;
        }
        it = importCache.emplace(key, *fresh).first;
        if (importer) {
            importer->held(key);
        }
    }
    it->second.used = Clock::now();
    source = it->second.image;
    chroma = it->second.chroma;
    return true;
}

void XrCompositor::Impl::takeFromClient(VkImage image)
{
    // The client writes its buffer outside this device's queues (a foreign queue family): ours for this copy only.
    const uint32_t foreign = queueFamilyForeign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    barrier(image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT, foreign,
            queueFamily);
}

void XrCompositor::Impl::handBackToClient(VkImage image)
{
    const uint32_t foreign = queueFamilyForeign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    barrier(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, 0, queueFamily,
            foreign);
}

void XrCompositor::Impl::dropImport(const ImportedBuffer &imported, std::vector<std::pair<VkImage, VkDeviceMemory>> *later)
{
    if (!later) {
        freeLater([device = device, imported] {
            destroyImportNow(device, imported);
        });
        return;
    }
    const std::pair<VkImage, VkDeviceMemory> parts[2] = {{imported.image, imported.memory}, {imported.chroma, imported.chromaMemory}};
    for (const auto &[image, memory] : parts) {
        if (image != VK_NULL_HANDLE) {
            later->emplace_back(image, memory);
        }
    }
}

void XrCompositor::Impl::destroyImportNow(VkDevice device, const ImportedBuffer &imported)
{
    const std::pair<VkImage, VkDeviceMemory> parts[2] = {{imported.image, imported.memory}, {imported.chroma, imported.chromaMemory}};
    for (const auto &[image, memory] : parts) {
        if (image != VK_NULL_HANDLE) {
            vkDestroyImage(device, image, nullptr);
        }
        if (memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, memory, nullptr);
        }
    }
}

void XrCompositor::Impl::freeLater(std::function<void()> free)
{
    if (importer) {
        importer->post(std::move(free));
    } else {
        free();
    }
}

void XrCompositor::Impl::freeImageLater(VkImage image, VkDeviceMemory memory)
{
    if (image == VK_NULL_HANDLE && memory == VK_NULL_HANDLE) {
        return;
    }
    freeLater([device = device, image, memory] {
        if (image != VK_NULL_HANDLE) {
            vkDestroyImage(device, image, nullptr);
        }
        if (memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, memory, nullptr);
        }
    });
}

void XrCompositor::Impl::pruneImports(const LayerBridge::Frame &taken)
{
    // The Importer's work first.
    if (importer) {
        for (auto &[key, result] : importer->collect()) {
            if (!result) {
                if (failedImports.size() >= kFailedImportsKept) {
                    failedImports.clear();
                }
                failedImports[key] = Clock::now();
                continue;
            }
            const auto [it, inserted] = importCache.try_emplace(key, *result);
            if (inserted) {
                it->second.used = Clock::now();
            } else {
                dropImport(*result, nullptr); // imported here meanwhile
            }
        }
    }
    // Imports are kept by the memory they show, which outlives a client's buffer object (another one, Firefox's after a
    // seek, may show it): a client's buffer gone takes none with it; unused ones go below. Frames not taken for long
    // (the bridge stopped listing what went): all of them.
    // Each import let go: the Importer may make it again.
    const auto release = [this](const std::string &key, const ImportedBuffer &imported) {
        dropImport(imported, nullptr);
        if (importer) {
            importer->released(key);
        }
    };
    if (taken.dropAllImports) {
        failedImports.clear();
        for (const auto &[key, imported] : importCache) {
            release(key, imported);
        }
        importCache.clear();
    }
    const Clock::time_point now = Clock::now();
    std::erase_if(importCache, [&](const auto &entry) {
        if (now - entry.second.used < importKeptUnused) {
            return false;
        }
        release(entry.first, entry.second);
        return true;
    });
    while (importCache.size() > kImportsKept) {
        auto oldest = std::min_element(importCache.begin(), importCache.end(), [](const auto &a, const auto &b) {
            return a.second.used < b.second.used;
        });
        release(oldest->first, oldest->second);
        importCache.erase(oldest);
    }
}

VkImage XrCompositor::Impl::uploadShm(SurfaceLayer &layer, const BufferHandoff &buffer, VkFormat format)
{
    const VkDeviceSize size = VkDeviceSize(buffer.pixels.size());
    if (layer.stagingSize < size) {
        if (layer.staging != VK_NULL_HANDLE) {
            vkDestroyBuffer(device, layer.staging, nullptr);
            vkFreeMemory(device, layer.stagingMemory, nullptr);
            layer.staging = VK_NULL_HANDLE;
            layer.stagingSize = 0;
        }
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = size;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        vkCreateBuffer(device, &bci, nullptr, &layer.staging);
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, layer.staging, &requirements);
        const int32_t type = memoryType(requirements.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = requirements.size;
        mai.memoryTypeIndex = uint32_t(type);
        if (type < 0 || vkAllocateMemory(device, &mai, nullptr, &layer.stagingMemory) != VK_SUCCESS) {
            vkDestroyBuffer(device, layer.staging, nullptr);
            layer.staging = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
        vkBindBufferMemory(device, layer.staging, layer.stagingMemory, 0);
        vkMapMemory(device, layer.stagingMemory, 0, VK_WHOLE_SIZE, 0, &layer.stagingMapped);
        layer.stagingSize = size;
    }
    std::memcpy(layer.stagingMapped, buffer.pixels.constData(), size_t(size));

    // The pixels go into a device image the pass samples (kept with the layer, remade when the buffer changes).
    const bool nv12 = buffer.drmFormat == DRM_FORMAT_NV12;
    const bool p010 = buffer.drmFormat == DRM_FORMAT_P010; // a camera's HDR picture: as NV12, 16-bit samples
    const bool planar = nv12 || p010;
    // Only the part that changed (shmDamage), onto the kept image of the last uploaded picture.
    const bool partial = !buffer.shmDamage.isEmpty() && !planar;
    if (layer.sourceImage == VK_NULL_HANDLE || layer.sourceFormat != format || layer.sourceWidth != buffer.width
        || layer.sourceHeight != buffer.height || (planar && layer.sourceChroma == VK_NULL_HANDLE)) {
        if (partial) {
            return VK_NULL_HANDLE; // no picture to put the part onto (the copies drop such a picture before: not reached)
        }
        if (layer.sourceImage != VK_NULL_HANDLE) {
            vkDestroyImage(device, layer.sourceImage, nullptr);
            vkFreeMemory(device, layer.sourceMemory, nullptr);
        }
        if (layer.sourceChroma != VK_NULL_HANDLE) {
            vkDestroyImage(device, layer.sourceChroma, nullptr);
            vkFreeMemory(device, layer.sourceChromaMemory, nullptr);
            layer.sourceChroma = VK_NULL_HANDLE;
        }
        if (planar && !createImage(p010 ? VK_FORMAT_R16G16_UNORM : VK_FORMAT_R8G8_UNORM, buffer.width / 2, buffer.height / 2,
                                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, layer.sourceChroma, layer.sourceChromaMemory)) {
            layer.sourceChroma = VK_NULL_HANDLE;
            return VK_NULL_HANDLE;
        }
        int spareWidth = buffer.width, spareHeight = buffer.height;
        if ((planar || !takeSpareImage(false, format, spareWidth, spareHeight, false, layer.sourceImage, layer.sourceMemory))
            && !createImage(format, buffer.width, buffer.height, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            layer.sourceImage, layer.sourceMemory)) {
            return VK_NULL_HANDLE;
        }
        layer.sourceFormat = format;
        layer.sourceWidth = buffer.width;
        layer.sourceHeight = buffer.height;
    }
    if (partial) {
        barrier(layer.sourceImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT); // (its pixels kept)
    } else {
        barrier(layer.sourceImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    }
    VkBufferImageCopy region{};
    region.bufferRowLength = nv12 ? uint32_t(buffer.stride) : p010 ? uint32_t(buffer.stride) / 2 : uint32_t(buffer.stride) / bytesPerPixel(format);
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {uint32_t(buffer.width), uint32_t(buffer.height), 1};
    if (partial) {
        region.imageOffset = {buffer.shmDamage.x(), buffer.shmDamage.y(), 0};
        region.imageExtent = {uint32_t(buffer.shmDamage.width()), uint32_t(buffer.shmDamage.height()), 1};
    }
    vkCmdCopyBufferToImage(cmd, layer.staging, layer.sourceImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barrier(layer.sourceImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    if (planar) {
        // Its chroma plane after the luma rows: interleaved Cb Cr, half the size each way.
        barrier(layer.sourceChroma, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkBufferImageCopy chroma = region;
        chroma.bufferOffset = VkDeviceSize(buffer.stride) * buffer.height;
        chroma.bufferRowLength = uint32_t(buffer.stride) / (p010 ? 4 : 2);
        chroma.imageExtent = {uint32_t(buffer.width / 2), uint32_t(buffer.height / 2), 1};
        vkCmdCopyBufferToImage(cmd, layer.staging, layer.sourceChroma, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &chroma);
        barrier(layer.sourceChroma, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    }
    return layer.sourceImage;
}

bool XrCompositor::Impl::recordCopy(SurfaceLayer &layer, const BufferHandoff &buffer, VkImage swapchainImage,
                                    const Target &target, const SurfaceGeometry &geometry, bool outline, float radius,
                                    std::vector<std::pair<VkImage, VkDeviceMemory>> &imports)
{
    const bool client = buffer.kind == BufferHandoff::Kind::Dmabuf;
    // Luma and chroma apart (P010, NV12): a client's video (Firefox's VA-API decoder's: HDR or SDR), or a camera's picture.
    const bool yuvFormat = (target.flags & (kYuvBt2020 | kYuvBt709)) != 0;
    const bool planar = client ? yuvDmabuf(target, buffer) : yuvFormat;
    if (yuvFormat && !planar) {
        return false; // (no chroma plane to make its colour from)
    }
    VkImage source = VK_NULL_HANDLE;
    VkImage chroma = VK_NULL_HANDLE;
    if (!client) {
        source = uploadShm(layer, buffer, target.source);
        chroma = planar ? layer.sourceChroma : VK_NULL_HANDLE;
    } else if (!dmabufSources(buffer, target.source, planar, imports, source, chroma)) {
        return false;
    }
    if (source == VK_NULL_HANDLE || (planar && chroma == VK_NULL_HANDLE)) {
        return false;
    }
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descriptorPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &setLayout;
    if (vkAllocateDescriptorSets(device, &dsai, &set) != VK_SUCCESS) {
        return false;
    }
    const VkImageView sourceView = view(source, planar ? lumaFormat(buffer.drmFormat) : target.source, VK_IMAGE_USAGE_SAMPLED_BIT);
    const VkImageView chromaView = planar ? view(chroma, chromaFormat(buffer.drmFormat), VK_IMAGE_USAGE_SAMPLED_BIT) : sourceView;
    const VkImageView passView = view(layer.passImage, target.storage, VK_IMAGE_USAGE_STORAGE_BIT);
    if (sourceView == VK_NULL_HANDLE || chromaView == VK_NULL_HANDLE || passView == VK_NULL_HANDLE) {
        return false;
    }
    const VkDescriptorImageInfo sourceInfo{sampler, sourceView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo chromaInfo{planar ? chromaSampler : sampler, chromaView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo passInfo{VK_NULL_HANDLE, passView, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[3] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
                                      {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    writes[0].dstSet = set;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &sourceInfo;
    writes[1].dstSet = set;
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[1].pImageInfo = &passInfo;
    writes[2].dstSet = set;
    writes[2].dstBinding = 2;
    writes[2].descriptorCount = 1;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[2].pImageInfo = &chromaInfo;
    vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);

    // The pass writes the scratch image (storage), which is copied as it is into the swapchain image: the runtime's
    // sRGB swapchains cannot be storage images on NVIDIA, and its images are made without extended usage.
    barrier(layer.passImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, target.floatOutput ? pipelineRgba16f : pipelineRgba8);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &set, 0, nullptr);
    PassParams params{{buffer.shownWidth(), buffer.shownHeight()},
                            {geometry.x, geometry.y},
                            {geometry.windowWidth, geometry.windowHeight},
                            radius,
                            target.flags | (outline ? kOutline : 0u),
                            uint32_t(target.decode.curve),
                            target.decode.exponent,
                            target.decode.gain,
                            (target.decode.convert ? 1u : 0u) | (target.decode.encodeSrgb ? 2u : 0u),
                            {}};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            params.m[row * 4 + col] = target.decode.matrix[size_t(row * 3 + col)];
        }
        params.m[row * 4 + 3] = target.decode.luma[size_t(row)];
    }
    // The corners are cut in window pixels: a surface's buffer may be shown at another size (Firefox's video:
    // only a buffer-sized part of a fullscreen video was left, the rest cut away as outside the window).
    params.scale[0] = geometry.width > 0 && buffer.shownWidth() > 0 ? float(geometry.width) / float(buffer.shownWidth()) : 1.0f;
    params.scale[1] = geometry.height > 0 && buffer.shownHeight() > 0 ? float(geometry.height) / float(buffer.shownHeight()) : 1.0f;
    params.crop[0] = buffer.cropX;
    params.crop[1] = buffer.cropY;
    // A film in vibrant colours: in the values the layer gets (an sRGB swapchain's are sRGB; a float one's linear, an SDR
    // film's 10-bit picture's too, or PQ-encoded as its description says; SDR values in another swapchain are left).
    if (geometry.vibrant) {
        const bool srgb = target.swapchain == VK_FORMAT_R8G8B8A8_SRGB;
        const Color::LayerTransfer transfer = buffer.plan.hdr.transfer;
        const bool pq = !srgb && transfer == Color::LayerTransfer::Pq;
        if (srgb || pq || target.floatOutput) {
            params.flags |= kVibrant | (buffer.plan.hdr.primaries == Color::LayerPrimaries::Bt2020 ? kLayerBt2020 : 0u)
                | (srgb ? kLayerSrgb : pq ? kLayerPq : 0u) | (transfer == Color::LayerTransfer::Sdr ? kLayerSdr : 0u);
            params.vibrance = Color::kVibrantAmount;
        }
    }
    // P010 HDR video: YUV->RGB overshoots where the half-size chroma meets a bright edge (a sun on black), and PQ is so
    // steep at the top that a little more code is thousands of nits (a halo around the sun; a frame
    // reached 5079 nits with MaxCLL 1000). Kept within the content's own peak, as a display's own peak clips it.
    if ((target.flags & kYuvBt2020) != 0 && buffer.plan.hdr.transfer == Color::LayerTransfer::Pq) {
        const float peak = std::max(buffer.plan.hdr.maxCllNits, buffer.plan.hdr.masteringMaxNits);
        if (peak > 0.0f) {
            const double y = std::pow(std::min(double(peak), 10000.0) / 10000.0, 2610.0 / 16384.0);
            params.yuvMax = float(std::pow((3424.0 / 4096.0 + 2413.0 / 128.0 * y) / (1.0 + 2392.0 / 128.0 * y), 2523.0 / 32.0));
        }
    }
    vkCmdPushConstants(cmd, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
    // The image's sides on the window's outline, kept clear in its smaller or enlarged copies too (a surface inside the
    // window, a video's, keeps its edges: the window is around them).
    layer.edges = 0;
    if (outline) {
        const int shownW = geometry.width > 0 ? geometry.width : buffer.shownWidth();
        const int shownH = geometry.height > 0 ? geometry.height : buffer.shownHeight();
        layer.edges = (geometry.x <= 0 ? 1u : 0u) | (geometry.y <= 0 ? 2u : 0u) | (geometry.x + shownW >= geometry.windowWidth ? 4u : 0u)
                      | (geometry.y + shownH >= geometry.windowHeight ? 8u : 0u);
    }
    // The client's images are ours only around the pass (taken here, after every step that can fail).
    if (client) {
        takeFromClient(source);
        if (chroma != VK_NULL_HANDLE) {
            takeFromClient(chroma);
        }
    }
    vkCmdDispatch(cmd, uint32_t(buffer.shownWidth() + 15) / 16, uint32_t(buffer.shownHeight() + 15) / 16, 1);
    if (client) {
        handBackToClient(source);
        if (chroma != VK_NULL_HANDLE) {
            handBackToClient(chroma);
        }
    }
    // The pass image stays in GENERAL: the full-size picture, kept for the filtered copies.
    barrier(layer.passImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    return recordShow(layer, swapchainImage);
}

/*!
 * The layer's picture into its swapchain image: the full-size image as it is, or at its level an
 * area-filtered copy in the image's top-left corner (one more row and column repeat its edge). From the pass image,
 * which holds the newest full-size picture in GENERAL layout.
 */
bool XrCompositor::Impl::recordShow(SurfaceLayer &layer, VkImage swapchainImage)
{
    const bool up = layer.level == Spatial::Sharpness::kUpLevel && (!sharpOff || layer.lens); // a lens' picture always
    const int shownWidth = Spatial::Sharpness::shownSize(layer.width, layer.level);
    const int shownHeight = Spatial::Sharpness::shownSize(layer.height, layer.level);
    const bool smaller = layer.level > 0 && !sharpOff && shownWidth < layer.width && shownHeight < layer.height;
    // A lens' picture already finer than the display (a camera's processor's twice-as-big one): made a pinhole's at its own
    // size (enlarged again, 6144 x 3456 a frame took the GPU past its frame time).
    const bool lensSame = layer.lens && !up && !smaller;
    if ((up && (layer.swapWidth < shownWidth || layer.swapHeight < shownHeight))
        || (!up && (layer.swapWidth < layer.width || layer.swapHeight < layer.height))) {
        return false; // the swapchain is not this level's (made for it before the image is acquired)
    }
    VkImage source = layer.passImage;
    uint32_t copyWidth = uint32_t(layer.width);
    uint32_t copyHeight = uint32_t(layer.height);
    if (up || smaller || lensSame) {
        // The copy: the full-size picture's size when smaller (its top-left part used), twice it when enlarged.
        const int imageWidth = up ? shownWidth : layer.width;
        const int imageHeight = up ? shownHeight : layer.height;
        if (layer.scaledImage != VK_NULL_HANDLE && (layer.scaledWidth != imageWidth || layer.scaledHeight != imageHeight)) {
            freeImageLater(layer.scaledImage, layer.scaledMemory); // (once a frame a layer: not in this frame's copies)
            layer.scaledImage = VK_NULL_HANDLE;
            layer.scaledMemory = VK_NULL_HANDLE;
        }
        if (layer.scaledImage == VK_NULL_HANDLE) {
            if (!createImage(layer.storage, imageWidth, imageHeight, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                             layer.scaledImage, layer.scaledMemory)) {
                layer.scaledImage = VK_NULL_HANDLE;
                return false;
            }
            layer.scaledWidth = imageWidth;
            layer.scaledHeight = imageHeight;
        }
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = descriptorPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &downsampleSetLayout;
        const VkImageView masterView = view(layer.passImage, layer.storage, VK_IMAGE_USAGE_STORAGE_BIT);
        const VkImageView scaledView = view(layer.scaledImage, layer.storage, VK_IMAGE_USAGE_STORAGE_BIT);
        if (vkAllocateDescriptorSets(device, &dsai, &set) != VK_SUCCESS || masterView == VK_NULL_HANDLE || scaledView == VK_NULL_HANDLE) {
            return false;
        }
        const VkDescriptorImageInfo infos[2] = {{VK_NULL_HANDLE, masterView, VK_IMAGE_LAYOUT_GENERAL},
                                                {VK_NULL_HANDLE, scaledView, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        for (uint32_t i = 0; i < 2; ++i) {
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &infos[i];
        }
        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
        // The values' encoding, for filtering in linear light: 8-bit sRGB, PQ, or linear already.
        // PQ (HDR video) is filtered in its own encoding, not in linear light: averaging a 1000 cd/m² sun with the black
        // around it in linear light spread its light into a ring that the runtime's mapping onto the CV1 showed as a halo
        // (the frame itself was clean). Video scalers work in the encoded values too.
        const uint32_t encoding = layer.format == VK_FORMAT_R8G8B8A8_SRGB ? 1u : 0u;
        const LiveRoomLens lens = layer.lens.value_or(LiveRoomLens{});
        const int toWidth = lensSame ? layer.width : shownWidth, toHeight = lensSame ? layer.height : shownHeight;
        const DownsampleParams params{{layer.width, layer.height},
                                      {toWidth, toHeight},
                                      encoding,
                                      up || lensSame ? (layer.lens ? 2u : 1u) : 0u,
                                      layer.edges,
                                      layer.sharpen,
                                      {lens.fx, lens.fy, lens.cx, lens.cy},
                                      {lens.k1, lens.k2, lens.k3, lens.k4},
                                      {lens.k5, lens.k6, lens.p1, lens.p2},
                                      lens.focal,
                                      lens.feather,
                                      {},
                                      {layer.rowsTurn[0], layer.rowsTurn[1], layer.rowsTurn[2], lensSame ? 1.0f : 2.0f},
                                      {layer.view[0], layer.view[1], layer.view[2], layer.view[3]}};
        layer.shownPose = layer.viewPose; // the picture made now: its place in the room
        barrier(layer.scaledImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layer.storage == VK_FORMAT_R16G16B16A16_SFLOAT ? downsampleRgba16f : downsampleRgba8);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, downsamplePipelineLayout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, downsamplePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
        vkCmdDispatch(cmd, uint32_t(toWidth + 1 + 15) / 16, uint32_t(toHeight + 1 + 15) / 16, 1);
        barrier(layer.scaledImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        source = layer.scaledImage;
        copyWidth = uint32_t(up || lensSame ? toWidth : shownWidth + 1);
        copyHeight = uint32_t(up || lensSame ? toHeight : shownHeight + 1);
    }
    layer.shownSource = source;
    layer.shownPictureWidth = source == layer.passImage || lensSame ? layer.width : shownWidth;
    layer.shownPictureHeight = source == layer.passImage || lensSame ? layer.height : shownHeight;
    layer.shownCopyWidth = copyWidth;
    layer.shownCopyHeight = copyHeight;
    barrier(swapchainImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {copyWidth, copyHeight, 1};
    vkCmdCopyImage(cmd, source, VK_IMAGE_LAYOUT_GENERAL, swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    // A swapchain bigger than the picture: its last column and row once more beside it, so the runtime's bilinear
    // sampling at the shown part's edge never reaches pixels of an older picture.
    const auto again = [&](int32_t fromX, int32_t fromY, int32_t toX, int32_t toY, uint32_t w, uint32_t h) {
        VkImageCopy edge = region;
        edge.srcOffset = {fromX, fromY, 0};
        edge.dstOffset = {toX, toY, 0};
        edge.extent = {w, h, 1};
        vkCmdCopyImage(cmd, source, VK_IMAGE_LAYOUT_GENERAL, swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &edge);
    };
    const bool wider = uint32_t(layer.swapWidth) > copyWidth;
    const bool taller = uint32_t(layer.swapHeight) > copyHeight;
    if (wider) {
        again(int32_t(copyWidth) - 1, 0, int32_t(copyWidth), 0, 1, copyHeight);
    }
    if (taller) {
        again(0, int32_t(copyHeight) - 1, 0, int32_t(copyHeight), copyWidth, 1);
    }
    if (wider && taller) {
        again(int32_t(copyWidth) - 1, int32_t(copyHeight) - 1, int32_t(copyWidth), int32_t(copyHeight), 1, 1);
    }
    // OpenXR wants a colour swapchain image back in COLOR_ATTACHMENT_OPTIMAL.
    barrier(swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);
    if (!up && !smaller) {
        layer.level = 0;
    }
    layer.shownWidth = up || smaller ? shownWidth : layer.width;
    layer.shownHeight = up || smaller ? shownHeight : layer.height;
    return true;
}

bool XrCompositor::Impl::createHostBuffer(VkDeviceSize size, HostBuffer &buffer, bool readBack)
{
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &bci, nullptr, &buffer.buffer) != VK_SUCCESS) {
        buffer = HostBuffer();
        return false;
    }
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, buffer.buffer, &requirements);
    const int32_t type = readBack ? readBackMemoryType(requirements.memoryTypeBits)
                                  : memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = requirements.size;
    mai.memoryTypeIndex = uint32_t(type);
    if (type < 0 || vkAllocateMemory(device, &mai, nullptr, &buffer.memory) != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer.buffer, nullptr);
        buffer = HostBuffer();
        return false;
    }
    vkBindBufferMemory(device, buffer.buffer, buffer.memory, 0);
    if (vkMapMemory(device, buffer.memory, 0, size, 0, &buffer.mapped) != VK_SUCCESS) {
        freeHostBuffer(buffer);
        return false;
    }
    buffer.size = size;
    return true;
}

bool XrCompositor::Impl::createDeviceBuffer(VkDeviceSize size, VkBuffer &buffer, VkDeviceMemory &memory)
{
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    buffer = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
    if (vkCreateBuffer(device, &bci, nullptr, &buffer) != VK_SUCCESS) {
        buffer = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    const int32_t type = memoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = requirements.size;
    mai.memoryTypeIndex = uint32_t(type);
    if (type < 0 || vkAllocateMemory(device, &mai, nullptr, &memory) != VK_SUCCESS) {
        vkDestroyBuffer(device, buffer, nullptr);
        buffer = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(device, buffer, memory, 0);
    return true;
}

void XrCompositor::Impl::freeHostBuffer(HostBuffer &buffer)
{
    // (At a frame's start or the end: the last frame's copies are done, nothing uses it.)
    if (buffer.memory != VK_NULL_HANDLE) {
        if (buffer.mapped) {
            vkUnmapMemory(device, buffer.memory);
        }
        vkFreeMemory(device, buffer.memory, nullptr);
    }
    if (buffer.buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device, buffer.buffer, nullptr);
    }
    buffer = HostBuffer();
}

void XrCompositor::Impl::endWorker(std::unique_ptr<Video3d::DepthWorker> worker)
{
    if (worker) {
        endingWorkers.push_back(std::async(std::launch::async, [worker = std::move(worker)]() mutable {
            worker.reset();
        }));
    }
}

void XrCompositor::Impl::waitEyeWork()
{
    eyeWaitLast = 0.0;
    if (!eyeWorkPending) {
        return;
    }
    const Clock::time_point start = Clock::now();
    const VkResult waited = vkWaitForFences(device, 1, &eyeFence, VK_TRUE, 1'000'000'000ull);
    vkResetFences(device, 1, &eyeFence);
    // A burst's parts, once the card has written them, handed to the recording to write from where they are (none
    // touched if the wait failed: the card may still be on them); the buffers it wrote freed.
    if (waited == VK_SUCCESS) {
        for (BurstCapture &burst : burstsPending) {
            for (BurstPart &part : burst.parts) {
                if (burst.complete && video3dRecorder) {
                    video3dRecorder->gridInPlace(burst.stream, burst.colour, part.name.constData(), part.type, part.width, part.height, part.channels,
                                                 part.buffer.mapped, [returns = burstReturns, buffer = part.buffer] {
                                                     std::lock_guard lock(returns->mutex);
                                                     returns->written.push_back(buffer);
                                                 });
                } else {
                    freeHostBuffer(part.buffer);
                }
            }
        }
        burstsPending.clear();
    }
    std::vector<HostBuffer> written;
    {
        std::lock_guard lock(burstReturns->mutex);
        written.swap(burstReturns->written);
    }
    for (HostBuffer &buffer : written) {
        freeHostBuffer(buffer);
    }
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    eyeWaitSum += ms;
    eyeWaitLast = ms;
    eyeWaitMost = std::max(eyeWaitMost, ms);
    ++eyeWaits;
    for (VkImageView v : eyeViews) {
        vkDestroyImageView(device, v, nullptr);
    }
    eyeViews.clear();
    eyeWorkPending = false;
    if (eyeTimed) {
        eyeTimed = false;
        uint64_t stamps[2] = {0, 0};
        if (vkGetQueryPoolResults(device, eyeQueries, 0, 2, sizeof(stamps), stamps, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const double gpuMs = double((stamps[1] - stamps[0]) & timestampMask) * double(timestampPeriod) / 1e6;
            eyeGpuSum += gpuMs;
            eyeGpuMost = std::max(eyeGpuMost, gpuMs);
            ++eyeGpuCount;
        }
    }
}

void XrCompositor::Impl::freeEyes(Video3dWindow &w)
{
    for (EyePicture &e : w.eyes) {
        if (e.swapchain != XR_NULL_HANDLE) {
            spareSwapchains.push_back({e.swapchain, std::move(e.images), e.format, e.swapWidth, e.swapHeight, Clock::now()});
        }
        if (e.makingFull.made.valid()) {
            orphanPassImages.push_back(std::move(e.makingFull)); // (freed once made, not waited for here)
        }
        if (e.making.valid()) { // (still being made: a spare once made, not waited for here)
            PendingSwapchain making;
            making.format = e.makingFormat;
            making.width = uint32_t(e.makingWidth);
            making.height = uint32_t(e.makingHeight);
            making.made = std::move(e.making);
            orphanSwapchains.push_back(std::move(making));
        }
        freeImageLater(e.image, e.memory);
        freeImageLater(e.full, e.fullMemory);
        if (e.keys != VK_NULL_HANDLE) {
            freeLater([device = device, keys = e.keys, memory = e.keysMemory] {
                vkDestroyBuffer(device, keys, nullptr);
                vkFreeMemory(device, memory, nullptr);
            });
        }
        e = EyePicture();
    }
    if (w.guide != VK_NULL_HANDLE) {
        freeLater([device = device, guide = w.guide, memory = w.guideMemory] {
            vkDestroyBuffer(device, guide, nullptr);
            vkFreeMemory(device, memory, nullptr);
        });
        w.guide = VK_NULL_HANDLE;
        w.guideMemory = VK_NULL_HANDLE;
        w.guideSize = 0;
    }
    for (KeptPicture &k : w.kept) {
        freeImageLater(k.image, k.memory);
        k = KeptPicture();
    }
    w.eyesShown = false;
}

const XrCompositor::Impl::Video3dWindow *XrCompositor::Impl::convertedWindow(int windowId) const
{
    const auto it = video3dWindows.find(windowId);
    if (it == video3dWindows.end()) {
        return nullptr;
    }
    const Video3dWindow &w = it->second;
    return w.kind == Video3d::PictureKind::Flat && w.eyesShown && w.eyes[0].swapchain != XR_NULL_HANDLE && w.eyes[1].swapchain != XR_NULL_HANDLE
        ? &w
        : nullptr;
}

void XrCompositor::Impl::updateVideo3d(LayerBridge &bridge, const LayerBridge::Frame &taken)
{
    ++video3dFrame;
    std::erase_if(endingWorkers, [](const std::future<void> &ending) {
        return ending.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });
    static const bool testOn = qEnvironmentVariableIntValue("RIFT_HOME_TEST_VIDEO3D") == 1; // desk checks: every window's 3D on
    std::set<int> wanted;
    if (video3dPipelines) {
        const Clock::time_point now = Clock::now();
        for (const auto &[id, buffer] : taken.buffers) {
            surfacePictures[id].push_back(now);
        }
        for (auto it = surfacePictures.begin(); it != surfacePictures.end();) {
            while (!it->second.empty() && now - it->second.front() > std::chrono::seconds(2)) {
                it->second.pop_front();
            }
            it = it->second.empty() ? surfacePictures.erase(it) : std::next(it);
        }
    } else {
        surfacePictures.clear();
    }
    const auto picturesOf = [this](uint64_t id) {
        const auto it = surfacePictures.find(id);
        return it == surfacePictures.end() ? size_t(0) : it->second.size();
    };
    const auto videoLike = [this](uint64_t id) {
        return videoLayer(id);
    };
    // 3D films need nothing set up (their two pictures are there); 2D video made 3D needs the 3D setup's runtime and
    // model: without them its worker tells so (no model path) and the window stays 2D.
    if (video3dPipelines && !options.viewLocked) {
        const std::optional<Video3d::Runtime> runtime = Video3d::runtimeFromId(options.video3dRuntime);
        const QString model = options.video3dReady && runtime ? options.video3dModel : QString();
        for (const WindowPlacement &window : taken.windows) {
            const auto placed = layout.windows().find(window.windowId);
            if (placed == layout.windows().end()) {
                continue;
            }
            if (testOn && !placed->second.video3d) {
                layout.toggleVideo3d(window.windowId);
            }
            if (!placed->second.video3d) {
                continue;
            }
            // Its video: of its own surfaces covering a tenth of it or more, a video's picture first (videoLike), then the
            // one with the most new pictures lately (a browser's video over its page, not the page), then the largest;
            // none such: its largest.
            const int64_t windowArea = int64_t(window.width) * window.height;
            uint64_t largest = 0;
            int64_t largestArea = 0;
            size_t largestPictures = 0;
            bool largestVideo = false;
            uint64_t anyLargest = 0;
            int64_t anyArea = 0;
            for (const SurfacePlacement &surface : window.surfaces) {
                const int64_t area = int64_t(surface.width) * surface.height;
                if (area > anyArea) {
                    anyArea = area;
                    anyLargest = surface.surfaceId;
                }
                if (!surface.clipped || area * 10 < windowArea) {
                    continue;
                }
                const size_t pictures = picturesOf(surface.surfaceId);
                const bool video = videoLike(surface.surfaceId);
                if (largest == 0 || video > largestVideo
                    || (video == largestVideo && (pictures > largestPictures || (pictures == largestPictures && area > largestArea)))) {
                    largest = surface.surfaceId;
                    largestArea = area;
                    largestPictures = pictures;
                    largestVideo = video;
                }
            }
            if (largest == 0) {
                largest = anyLargest;
            }
            if (largest == 0) {
                continue;
            }
            wanted.insert(window.windowId);
            Video3dWindow &w = video3dWindows[window.windowId];
            // The one shown stays unless another is a video's and it is not, or both are alike and the other clearly has
            // more pictures (a page's animation, a paused video).
            if (w.surface != 0 && w.surface != largest && videoLike(w.surface) >= largestVideo
                && (videoLike(w.surface) > largestVideo || picturesOf(w.surface) + 10 > largestPictures)
                && std::any_of(window.surfaces.begin(), window.surfaces.end(), [&w](const SurfacePlacement &surface) {
                       return surface.surfaceId == w.surface;
                   })) {
                largest = w.surface;
            }
            w.others.clear();
            for (const SurfacePlacement &surface : window.surfaces) {
                if (surface.surfaceId != largest) {
                    w.others.push_back(surface.surfaceId);
                }
            }
            if (w.worker && (w.runtime != options.video3dRuntime || w.model != model || w.cardPci != options.video3dCardPci)) {
                endWorker(std::move(w.worker)); // the setup changed: made again with the new one
                w.kind = Video3d::PictureKind::Unknown;
                w.hasShift = false;
                w.model3d = Video3d::DepthWorker::Model::Waiting;
            }
            if (!w.worker) {
                const QString cache = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + QStringLiteral("/rift-home/video3d");
                w.worker = std::make_unique<Video3d::DepthWorker>(runtime.value_or(Video3d::Runtime::OnnxRuntime), model, cache, true, options.video3dCardPci);
                if (!video3dRecorderLooked) {
                    video3dRecorderLooked = true;
                    video3dRecorder = Video3d::Recorder::fromEnvironment();
                    if (video3dRecorder) {
                        qCInfo(lcXr).noquote() << "3D video: recording into" << video3dRecorder->directory();
                    }
                }
                w.worker->setRecorder(video3dRecorder);
                newVideo3dStream(window.windowId, w, 2);
                w.runtime = options.video3dRuntime;
                w.model = model;
                w.cardPci = options.video3dCardPci;
                w.pictureWidth = w.pictureHeight = 0;
            }
            w.worker->setStrength(options.video3dStrength); // (Settings' depth and look, chosen while it plays: from its next picture)
            w.worker->setRounder(options.video3dRounder);
            if (w.surface != largest) {
                // Another surface (a browser makes a new one for its video now and then): its pictures kept until now
                // are not this one's; the eyes keep showing the last pair until the next. The same video (the same
                // size: recordVideo3d) goes on as it was, not decided again.
                for (KeptPicture &k : w.kept) {
                    if (video3dRecorder && k.id != 0 && !k.shown) {
                        video3dRecorder->event("drop", w.stream(), k.id, {{"queue", 5}}); // its surface replaced before its eyes
                    }
                    k.id = 0;
                }
                for (const SurfacePlacement &surface : window.surfaces) {
                    if (surface.surfaceId == largest) {
                        qCInfo(lcXr).noquote() << "3D video: window" << window.windowId << QString::fromStdString(window.appId) << "shows surface"
                                               << largest << QStringLiteral("%1x%2").arg(surface.width).arg(surface.height) << "in 3D ("
                                               << picturesOf(largest) << "new pictures in 2 s)";
                    }
                }
                w.surface = largest;
            }
        }
    }
    for (auto it = video3dWindows.begin(); it != video3dWindows.end();) {
        if (wanted.contains(it->first)) {
            ++it;
            continue;
        }
        Video3dWindow &w = it->second;
        if (w.filmTold) {
            PointerEvent e;
            e.type = PointerEvent::Type::Film3d; // (pressed false: no 3D film now)
            e.windowId = it->first;
            bridge.sendInput(e);
        }
        freeEyes(w);
        for (auto &slot : w.probeSlots) {
            freeHostBuffer(slot.buffer);
            slot = {};
        }
        freeHostBuffer(w.shift);
        endWorker(std::move(w.worker));
        layout.setStereo(it->first, Spatial::Stereo::Off);
        it = video3dWindows.erase(it);
    }
    if (Clock::now() - video3dStatsAt >= std::chrono::seconds(10)) {
        video3dStatsAt = Clock::now();
        for (auto &[windowId, w] : video3dWindows) {
            if (w.kind == Video3d::PictureKind::Flat) {
                qCInfo(lcXr).noquote() << "3D video: window" << windowId << "10 s:" << w.keptNow << "pictures," << w.pairsNow << "shown in 3D ("
                                       << w.ownDepthNow << "with their own depth),"
                                       << w.depthsNow << "depths (" << QString::number(w.depthsNow ? w.depthMsNow / w.depthsNow : 0.0, 'f', 1)
                                       << "ms each, the model" << QString::number(w.depthsNow ? w.modelMsNow / w.depthsNow : 0.0, 'f', 1) << "ms, the shift"
                                       << QString::number(w.depthsNow ? w.shiftMsNow / w.depthsNow : 0.0, 'f', 1) << "ms; the CPU"
                                       << QString::number(w.depthsNow ? w.cpuMsNow / w.depthsNow : 0.0, 'f', 1) << "ms a picture); the shift moved"
                                       << QString::number(w.shiftChangesNow ? w.shiftChangeNow / w.shiftChangesNow : 0.0, 'f', 3)
                                       << "px a picture (an eye 1920 wide)," << QString::number(w.shiftChangesNow ? 100.0 * w.shiftChangeOverNow / w.shiftChangesNow : 0.0, 'f', 1)
                                       << "% of the film over a quarter pixel";
            }
            w.keptNow = w.pairsNow = w.ownDepthNow = w.depthsNow = 0;
            w.depthMsNow = w.modelMsNow = w.shiftMsNow = w.cpuMsNow = w.shiftChangeNow = w.shiftChangeOverNow = 0.0;
            w.shiftChangesNow = 0;
        }
        if (waitWithModel.frames + waitWithoutModel.frames > 0) {
            qCInfo(lcXr).noquote() << "3D video: 10 s: the copies' wait for the card while a model ran" << waitWithModel.toString()
                                   << "| while none ran" << waitWithoutModel.toString() << "| the frame's wait for the last frame's eyes (mean/most)"
                                   << QString::number(eyeWaits ? eyeWaitSum / eyeWaits : 0.0, 'f', 2) + QLatin1Char('/') + QString::number(eyeWaitMost, 'f', 2)
                                   << "ms (" << eyeWaits << "frames) | the eyes' work on the card (mean/most)"
                                   << QString::number(eyeGpuCount ? eyeGpuSum / eyeGpuCount : 0.0, 'f', 2) + QLatin1Char('/') + QString::number(eyeGpuMost, 'f', 2)
                                   << "ms";
        }
        waitWithModel = waitWithoutModel = GpuWait{};
        eyeWaitSum = eyeWaitMost = 0.0;
        eyeWaits = 0;
        eyeGpuSum = eyeGpuMost = 0.0;
        eyeGpuCount = 0;
    }
    // The workers' news: what the pictures are, the newest shifts, how the model is.
    for (auto &[windowId, w] : video3dWindows) {
        const Video3d::PictureKind kind = w.worker->kind();
        if (kind != w.kind) {
            w.kind = kind;
            layout.setStereo(windowId, kind == Video3d::PictureKind::SideBySide ? Spatial::Stereo::SideBySide
                                          : kind == Video3d::PictureKind::TopBottom ? Spatial::Stereo::TopBottom
                                                                                    : Spatial::Stereo::Off);
            const bool film = kind == Video3d::PictureKind::SideBySide || kind == Video3d::PictureKind::TopBottom;
            const auto placed = layout.windows().find(windowId);
            const bool mpv = placed != layout.windows().end() && placed->second.appId == "mpv";
            if (film) {
                const QString pictures = kind == Video3d::PictureKind::SideBySide ? QStringLiteral("Its two pictures side by side: each eye sees its own.")
                                                                                  : QStringLiteral("Its two pictures one over the other: each eye sees its own.");
                // mpv draws its controls and subtitles across both pictures: hidden while it shows in 3D (its script).
                showHint(QStringLiteral("3D film"),
                         mpv ? pictures + QStringLiteral(" mpv's controls and subtitles are hidden while it shows in 3D.") : pictures, 3);
            }
            if (film != w.filmTold) {
                w.filmTold = film;
                PointerEvent e;
                e.type = PointerEvent::Type::Film3d;
                e.windowId = windowId;
                e.pressed = film;
                bridge.sendInput(e);
            }
        }
        // A 3D film that fills its window with a full picture each eye: the window shows larger, each eye's picture
        // filling it at the film's own shape (Spatial::windowStretch); as its pixels otherwise.
        {
            const Spatial::Stereo mode = kind == Video3d::PictureKind::SideBySide ? Spatial::Stereo::SideBySide
                : kind == Video3d::PictureKind::TopBottom                        ? Spatial::Stereo::TopBottom
                                                                                 : Spatial::Stereo::Off;
            for (const WindowPlacement &window : taken.windows) {
                if (window.windowId != windowId) {
                    continue;
                }
                std::pair<float, float> stretch{1.0f, 1.0f};
                for (const SurfacePlacement &surface : window.surfaces) {
                    if (mode != Spatial::Stereo::Off && surface.surfaceId == w.surface
                        && int64_t(surface.width) * surface.height * 10 >= int64_t(window.width) * window.height * 9) {
                        stretch = Spatial::windowStretch(mode, surface.width, surface.height);
                    }
                }
                layout.setStretch(windowId, stretch.first, stretch.second);
            }
        }
        if (std::optional<Video3d::DepthWorker::Depth> depth = w.worker->take()) {
            if (video3dRecorder) {
                video3dRecorder->event("depth-taken", depth->stream, depth->id, {{"frame", double(video3dFrame)}});
            }
            const VkDeviceSize bytes = VkDeviceSize(depth->shift.size() * sizeof(float));
            if (w.shift.size != bytes) {
                freeHostBuffer(w.shift);
                w.hasShift = false;
                if (!createHostBuffer(bytes, w.shift)) {
                    continue;
                }
            }
            std::memcpy(w.shift.mapped, depth->shift.data(), size_t(bytes)); // (no copy runs now: the last frame's are done)
            static const bool keepDepth = !qEnvironmentVariable("RIFT_HOME_TEST_VIDEO3D_DUMP").isEmpty();
            if (keepDepth) {
                w.lastDepth = depth->values;
                w.lastShift = depth->shift;
                w.lastRegion = depth->region;
            }
            w.shiftSize = depth->size;
            w.shiftRegion = depth->region;
            w.shiftId = depth->id;
            w.hasShift = true;
            ++w.depthsNow;
            w.depthMsNow += depth->milliseconds;
            w.modelMsNow += depth->modelMilliseconds;
            w.shiftMsNow += depth->shiftMilliseconds;
            w.cpuMsNow += depth->cpuMilliseconds;
            if (depth->shiftChange >= 0.0f) {
                w.shiftChangeNow += depth->shiftChange;
                w.shiftChangeOverNow += depth->shiftChangeOver;
                ++w.shiftChangesNow;
            }
        }
        const Video3d::DepthWorker::Model model = w.worker->model();
        if (model == Video3d::DepthWorker::Model::Loading) {
            if (w.model3d != model) {
                w.loadingSince = Clock::now();
            } else if (!w.loadingHinted && Clock::now() - w.loadingSince > std::chrono::seconds(2)) {
                w.loadingHinted = true;
                showHint(QStringLiteral("3D"), QStringLiteral("Getting the depth model ready for your graphics card: the first time takes about a minute."), 8);
            }
        } else if (model == Video3d::DepthWorker::Model::Failed && w.model3d != model) {
            if (w.model.isEmpty()) {
                // What is missing, by name, and where to set it.
                showHint(options.video3dNeed.isEmpty() ? QStringLiteral("3D is not set up") : options.video3dNeed,
                         QStringLiteral("This video is 2D. ") + (options.video3dNeedHow.isEmpty()
                                                                     ? QStringLiteral("Choose a runtime and a depth model in Settings, Display & Room, 3D setup.")
                                                                     : options.video3dNeedHow), 8);
            } else {
                showHint(QStringLiteral("3D did not start"), w.worker->error(), 8);
            }
        } else if (model == Video3d::DepthWorker::Model::Ready && w.worker->onCpu() && !w.cpuHinted) {
            w.cpuHinted = true;
            showHint(QStringLiteral("3D on the CPU"),
                     QStringLiteral("This ONNX Runtime has no graphics card support: far too slow for video (Settings, Display & Room, 3D setup)."), 8);
        }
        w.model3d = model;
    }
}

void XrCompositor::Impl::newVideo3dStream(int windowId, Video3dWindow &w, int reason)
{
    const Video3d::StreamId before = w.stream();
    w.windowId = windowId;
    ++w.generation;
    if (video3dRecorder) {
        video3dRecorder->event("reset", w.stream(), 0, {{"reason", reason}, {"fromGeneration", before.generation}});
        QJsonObject stream;
        stream.insert(QStringLiteral("window"), windowId);
        stream.insert(QStringLiteral("generation"), qint64(w.generation));
        stream.insert(QStringLiteral("runtime"), options.video3dRuntime);
        stream.insert(QStringLiteral("model"), options.video3dModel);
        stream.insert(QStringLiteral("card"), options.video3dCardName);
        stream.insert(QStringLiteral("cardPci"), options.video3dCardPci);
        stream.insert(QStringLiteral("strength"), double(options.video3dStrength));
        stream.insert(QStringLiteral("rounder"), options.video3dRounder);
        video3dRecorder->describe({{QStringLiteral("stream-%1-%2").arg(windowId).arg(w.generation), stream}});
    }
}

void XrCompositor::Impl::recordVideo3d(uint64_t surfaceId, SurfaceLayer &layer, const BufferHandoff *buffer, std::vector<XrSwapchain> &acquired)
{
    (void)acquired; // (the eyes are made after the copies: recordEyes)
    Video3dWindow *w = nullptr;
    int windowId = 0;
    for (auto &[id, candidate] : video3dWindows) {
        if (candidate.surface == surfaceId && candidate.worker) {
            w = &candidate;
            windowId = id;
            break;
        }
    }
    if (!w || layer.passImage == VK_NULL_HANDLE || layer.shownSource == VK_NULL_HANDLE) {
        return;
    }
    if (w->pictureWidth != layer.width || w->pictureHeight != layer.height) {
        // Another picture (another video, or the window's first): what it is decided again.
        w->pictureWidth = layer.width;
        w->pictureHeight = layer.height;
        w->worker->restart();
        newVideo3dStream(windowId, *w, 1);
        w->kind = Video3d::PictureKind::Unknown;
        w->hasShift = false;
        freeEyes(*w);
        layout.setStereo(windowId, Spatial::Stereo::Off);
    }
    const bool floatImages = layer.storage == VK_FORMAT_R16G16B16A16_SFLOAT;
    // This copy: a new source (its probe, kept picture and depth all carry its id). A buffer copied, or the same picture
    // shown again at another level ("reshow": no new buffer, the same picture as the source before).
    const uint64_t source = ++w->sources;
    if (video3dRecorder) {
        video3dRecorder->event(buffer ? "copy" : "reshow", w->stream(), source,
                               {{"frame", double(video3dFrame)}, {"token", buffer ? double(buffer->releaseToken) : 0.0},
                                {"buffer", buffer ? double(buffer->bufferId) : 0.0}, {"width", layer.width}, {"height", layer.height},
                                {"float", floatImages ? 1 : 0},
                                {"encoding", layer.hdr.transfer == Color::LayerTransfer::Pq ? 2 : layer.format == VK_FORMAT_R8G8B8A8_SRGB ? 1 : 0}});
    }
    // The probe: while what the picture is is not known, and for a 2D picture (the model's).
    w->probed = false;
    // Every picture its own depth: one with the picture before's (at most 30 a second, a 60 a second video's every other
    // picture, as before) showed the last picture's outlines beside whatever moved, in one eye or the other.
    // RIFT_HOME_VIDEO3D_PROBE_MS: at most one a so many milliseconds (before/after checks).
    static const auto probeEvery = std::chrono::milliseconds(std::max(qEnvironmentVariableIntValue("RIFT_HOME_VIDEO3D_PROBE_MS"), 0));
    const Clock::time_point now = Clock::now();
    if ((w->kind == Video3d::PictureKind::Unknown || w->kind == Video3d::PictureKind::Flat) && now - w->probedAt >= probeEvery) {
        const QSize size = Video3d::modelInputSize(layer.width, layer.height);
        const VkDeviceSize bytes = VkDeviceSize(size.width()) * size.height() * 4;
        Video3dWindow::ProbeSlot *slot = nullptr;
        for (Video3dWindow::ProbeSlot &candidate : w->probeSlots) {
            if (!candidate.pending) {
                slot = &candidate;
                break;
            }
        }
        if (slot && slot->buffer.size != bytes) {
            freeHostBuffer(slot->buffer);
        }
        if (slot && (slot->buffer.buffer != VK_NULL_HANDLE || createHostBuffer(bytes, slot->buffer))) {
            slot->size = size;
            w->probeSize = size;
            VkDescriptorSet set = VK_NULL_HANDLE;
            VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dsai.descriptorPool = descriptorPool;
            dsai.descriptorSetCount = 1;
            dsai.pSetLayouts = &probeSetLayout;
            const VkImageView picture = view(layer.passImage, layer.storage, VK_IMAGE_USAGE_STORAGE_BIT);
            if (picture != VK_NULL_HANDLE && vkAllocateDescriptorSets(device, &dsai, &set) == VK_SUCCESS) {
                const VkDescriptorImageInfo image{VK_NULL_HANDLE, picture, VK_IMAGE_LAYOUT_GENERAL};
                const VkDescriptorBufferInfo buffer{slot->buffer.buffer, 0, bytes};
                VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
                writes[0].dstSet = set;
                writes[0].dstBinding = 0;
                writes[0].descriptorCount = 1;
                writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                writes[0].pImageInfo = &image;
                writes[1].dstSet = set;
                writes[1].dstBinding = 1;
                writes[1].descriptorCount = 1;
                writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                writes[1].pBufferInfo = &buffer;
                vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
                const uint32_t encoding = layer.hdr.transfer == Color::LayerTransfer::Pq ? 2u : layer.format == VK_FORMAT_R8G8B8A8_SRGB ? 1u : 0u;
                const ProbeParams params{{layer.width, layer.height},
                                         {size.width(), size.height()},
                                         encoding,
                                         layer.hdr.referenceWhiteNits > 0.0f ? layer.hdr.referenceWhiteNits : 203.0f};
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, floatImages ? probeRgba16f : probeRgba8);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, probePipelineLayout, 0, 1, &set, 0, nullptr);
                vkCmdPushConstants(cmd, probePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
                vkCmdDispatch(cmd, uint32_t(size.width() + 15) / 16, uint32_t(size.height() + 15) / 16, 1);
                VkBufferMemoryBarrier toHost{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
                toHost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                toHost.srcQueueFamilyIndex = toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toHost.buffer = slot->buffer.buffer;
                toHost.size = VK_WHOLE_SIZE;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &toHost, 0, nullptr);
                w->probed = true;
                w->probedId = source;
                if (video3dRecorder) {
                    video3dRecorder->event("probe", w->stream(), source, {{"width", size.width()}, {"height", size.height()}});
                }
                w->probedAt = now;
                slot->id = w->probedId;
                slot->pending = true;
            }
        }
    }
    if (w->kind != Video3d::PictureKind::Flat) {
        return;
    }
    // The picture shown now kept, with its probe's id: the eyes are made from it when its depth comes. Twice the size of
    // the copy the window shows (an area-filtered copy of its full-size picture), or the full-size picture itself: the
    // eyes are warped at that size and made the shown size after, as the window's own copy is (a hair or a letter
    // shifted by part of a pixel kept as sharp in one eye as in the other; warped at the copy's size, each eye blurred
    // it by a different part of a pixel). (Always at full size, a 4K video's eyes cost the card 2 to 3 ms a picture.)
    if (layer.passImage == VK_NULL_HANDLE) {
        return;
    }
    const bool up = layer.level == Spatial::Sharpness::kUpLevel && (!sharpOff || layer.lens);
    const int scaleMode = layer.shownSource == layer.passImage ? -1 : up ? 1 : 0;
    const int warpWidth = scaleMode == 0 ? std::min(layer.width, 2 * layer.shownPictureWidth) : layer.width;
    const int warpHeight = scaleMode == 0 ? std::min(layer.height, 2 * layer.shownPictureHeight) : layer.height;
    const bool filtered = warpWidth < layer.width || warpHeight < layer.height;
    const size_t keptSlot = w->nextKept;
    KeptPicture &kept = w->kept[keptSlot];
    w->nextKept = (w->nextKept + 1) % w->kept.size();
    if (video3dRecorder && kept.id != 0 && !kept.shown) {
        video3dRecorder->event("drop", w->stream(), kept.id, {{"queue", 4}}); // its slot taken before its eyes were made
    }
    const uint32_t cw = uint32_t(warpWidth);
    const uint32_t ch = uint32_t(warpHeight);
    if (kept.image == VK_NULL_HANDLE || kept.storage != layer.storage || kept.width < int(cw) || kept.height < int(ch)) {
        freeImageLater(kept.image, kept.memory);
        kept = KeptPicture();
        if (!createImage(layer.storage, int(cw), int(ch), VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                         kept.image, kept.memory)) {
            kept = KeptPicture();
            return;
        }
        kept.storage = layer.storage;
        kept.width = int(cw);
        kept.height = int(ch);
    }
    if (filtered) {
        // The area filter the window's own smaller copies get (resample.comp), at twice the shown size.
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = descriptorPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &downsampleSetLayout;
        const VkImageView fullView = view(layer.passImage, layer.storage, VK_IMAGE_USAGE_STORAGE_BIT);
        const VkImageView keptView = view(kept.image, kept.storage, VK_IMAGE_USAGE_STORAGE_BIT);
        if (fullView == VK_NULL_HANDLE || keptView == VK_NULL_HANDLE || vkAllocateDescriptorSets(device, &dsai, &set) != VK_SUCCESS) {
            return;
        }
        const VkDescriptorImageInfo infos[2] = {{VK_NULL_HANDLE, fullView, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, keptView, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet writes[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        for (uint32_t i = 0; i < 2; ++i) {
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &infos[i];
        }
        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
        const DownsampleParams params{{layer.width, layer.height},
                                      {warpWidth, warpHeight},
                                      layer.format == VK_FORMAT_R8G8B8A8_SRGB ? 1u : 0u,
                                      0u,
                                      0u, // (the window's outline cleared in the eyes' own copy, not here)
                                      0.0f,
                                      {0.0f, 0.0f, 0.0f, 0.0f},
                                      {0.0f, 0.0f, 0.0f, 0.0f},
                                      {0.0f, 0.0f, 0.0f, 0.0f},
                                      0.0f,
                                      0.0f,
                                      {},
                                      {0.0f, 0.0f, 0.0f, 2.0f},
                                      {0.0f, 0.0f, 0.0f, 1.0f}};
        barrier(kept.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layer.storage == VK_FORMAT_R16G16B16A16_SFLOAT ? downsampleRgba16f : downsampleRgba8);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, downsamplePipelineLayout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, downsamplePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
        vkCmdDispatch(cmd, uint32_t(warpWidth + 1 + 15) / 16, uint32_t(warpHeight + 1 + 15) / 16, 1);
        barrier(kept.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    } else {
        barrier(kept.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {cw, ch, 1};
        vkCmdCopyImage(cmd, layer.passImage, VK_IMAGE_LAYOUT_GENERAL, kept.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        barrier(kept.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
    }
    kept.pictureWidth = warpWidth;
    kept.pictureHeight = warpHeight;
    kept.copyWidth = cw;
    kept.copyHeight = ch;
    // How the window shows it (recordShow): its own picture, or a smaller or larger copy of it.
    kept.eyeWidth = layer.shownCopyWidth;
    kept.eyeHeight = layer.shownCopyHeight;
    kept.shownWidth = layer.shownPictureWidth;
    kept.shownHeight = layer.shownPictureHeight;
    kept.scaleMode = scaleMode;
    kept.encoding = layer.format == VK_FORMAT_R8G8B8A8_SRGB ? 1u : 0u;
    kept.edges = layer.edges;
    kept.sharpen = layer.sharpen;
    kept.id = source;
    kept.probeId = w->probed ? w->probedId : 0;
    kept.frame = video3dFrame;
    kept.shown = false;
    ++w->keptNow;
    if (video3dRecorder) {
        video3dRecorder->event("kept", w->stream(), source,
                               {{"slot", double(keptSlot)}, {"warpWidth", warpWidth}, {"warpHeight", warpHeight}, {"eyeWidth", kept.eyeWidth},
                                {"eyeHeight", kept.eyeHeight}, {"shownWidth", kept.shownWidth}, {"shownHeight", kept.shownHeight},
                                {"scaleMode", kept.scaleMode}, {"probed", kept.probeId != 0 ? 1 : 0}});
    }
}

bool XrCompositor::Impl::recordEyes(Video3dWindow &w, const SurfaceLayer &layer, const KeptPicture &keptPicture, std::vector<XrSwapchain> &acquired)
{
    const KeptPicture *kept = &keptPicture;
    if (!w.hasShift || w.shift.buffer == VK_NULL_HANDLE || layer.format == VK_FORMAT_UNDEFINED) {
        return false;
    }
    const uint32_t cw = kept->eyeWidth;
    const uint32_t ch = kept->eyeHeight;
    const bool scaled = kept->scaleMode >= 0; // the warp's full-size eye made the window's copy's size after
    // Each eye's swapchain: the window's copy's size, the layer's format; a spare of that size, else new. Float pictures
    // (HDR, and most video): the warp writes its images themselves (two full pictures' copies a picture saved).
    static const bool dumping = !qEnvironmentVariable("RIFT_HOME_TEST_VIDEO3D_DUMP").isEmpty();
    const bool direct = !eyesDirectRefused && !dumping && layer.format == VK_FORMAT_R16G16B16A16_SFLOAT && kept->storage == VK_FORMAT_R16G16B16A16_SFLOAT;
    // A new size (a video replaced at another size): both eyes' swapchains made off the frame thread when no spare
    // fits (a 4K one held the frame 10-20 ms), the old ones shown until both are ready, then both changed together.
    {
        bool need[2] = {false, false};
        bool spareFits[2] = {false, false};
        for (int i = 0; i < 2; ++i) {
            const EyePicture &e = w.eyes[size_t(i)];
            need[i] = e.swapchain == XR_NULL_HANDLE || e.format != layer.format || e.swapWidth != int(cw) || e.swapHeight != int(ch) || e.direct != direct;
            for (const SpareSwapchain &spare : spareSwapchains) {
                spareFits[i] = spareFits[i] || (!direct && spare.format == layer.format && spare.width == int(cw) && spare.height == int(ch));
            }
        }
        const bool apart = (need[0] && !spareFits[0]) || (need[1] && !spareFits[1]);
        if (apart) {
            bool ready = true;
            for (int i = 0; i < 2; ++i) {
                EyePicture &e = w.eyes[size_t(i)];
                if (!need[i]) {
                    continue;
                }
                if (!e.making.valid() || e.makingWidth != int(cw) || e.makingHeight != int(ch) || e.makingFormat != layer.format || e.makingDirect != direct) {
                    if (e.making.valid()) {
                        PendingSwapchain old;
                        old.format = e.makingFormat;
                        old.width = uint32_t(e.makingWidth);
                        old.height = uint32_t(e.makingHeight);
                        old.made = std::move(e.making);
                        orphanSwapchains.push_back(std::move(old)); // (a spare once made)
                    }
                    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
                    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT
                        | (direct ? (XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT | (video3dRecorder ? XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT : 0)) : 0);
                    ci.format = layer.format;
                    ci.sampleCount = 1;
                    ci.width = cw;
                    ci.height = ch;
                    ci.faceCount = 1;
                    ci.arraySize = 1;
                    ci.mipCount = 1;
                    e.makingWidth = int(cw);
                    e.makingHeight = int(ch);
                    e.makingFormat = layer.format;
                    e.makingDirect = direct;
                    e.making = std::async(std::launch::async, [session = session, ci] {
                        MadeSwapchain m;
                        const Clock::time_point start = Clock::now();
                        m.ok = XR_SUCCEEDED(xrCreateSwapchain(session, &ci, &m.swapchain));
                        if (m.ok) {
                            uint32_t count = 0;
                            xrEnumerateSwapchainImages(m.swapchain, 0, &count, nullptr);
                            std::vector<XrSwapchainImageVulkan2KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
                            xrEnumerateSwapchainImages(m.swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(images.data()));
                            for (const XrSwapchainImageVulkan2KHR &image : images) {
                                m.images.push_back(image.image);
                            }
                        }
                        m.ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
                        return m;
                    });
                }
                ready = ready && e.making.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
            }
            if (!ready) {
                return false; // (the eyes made at the old size meanwhile stay shown)
            }
            MadeSwapchain made[2];
            bool ok = true;
            for (int i = 0; i < 2; ++i) {
                if (need[i]) {
                    made[i] = w.eyes[size_t(i)].making.get();
                    ok = ok && made[i].ok;
                    swapchainTime.add(made[i].ms);
                    ++swapchainCount;
                }
            }
            if (!ok) {
                for (int i = 0; i < 2; ++i) {
                    if (made[i].ok) {
                        spareSwapchains.push_back({made[i].swapchain, std::move(made[i].images), layer.format, int(cw), int(ch), Clock::now()});
                    }
                }
                if (direct) {
                    eyesDirectRefused = true;
                    qCInfo(lcXr) << "3D video: the runtime makes no swapchains the warp may write: the eyes go through images of their own";
                }
                return false;
            }
            for (int i = 0; i < 2; ++i) {
                EyePicture &e = w.eyes[size_t(i)];
                if (!need[i]) {
                    continue;
                }
                if (e.swapchain != XR_NULL_HANDLE) {
                    spareSwapchains.push_back({e.swapchain, std::move(e.images), e.format, e.swapWidth, e.swapHeight, Clock::now()});
                }
                e.swapchain = made[i].swapchain;
                e.images = std::move(made[i].images);
                e.direct = direct;
                e.format = layer.format;
                e.swapWidth = int(cw);
                e.swapHeight = int(ch);
            }
        }
    }
    for (EyePicture &e : w.eyes) {
        if (e.swapchain == XR_NULL_HANDLE || e.format != layer.format || e.swapWidth != int(cw) || e.swapHeight != int(ch) || e.direct != direct) {
            if (e.swapchain != XR_NULL_HANDLE) {
                spareSwapchains.push_back({e.swapchain, std::move(e.images), e.format, e.swapWidth, e.swapHeight, Clock::now()});
                e.swapchain = XR_NULL_HANDLE;
                e.images.clear();
            }
            for (auto spare = spareSwapchains.rbegin(); !direct && spare != spareSwapchains.rend(); ++spare) { // (a spare may not be writable)
                if (spare->format == layer.format && spare->width == int(cw) && spare->height == int(ch)) {
                    e.swapchain = spare->swapchain;
                    e.images = std::move(spare->images);
                    spareSwapchains.erase(std::next(spare).base());
                    ++swapchainsReused;
                    break;
                }
            }
            e.direct = false;
            if (e.swapchain == XR_NULL_HANDLE && direct) {
                XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
                ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT
                    | XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT | (video3dRecorder ? XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT : 0); // (a burst reads it)
                ci.format = layer.format;
                ci.sampleCount = 1;
                ci.width = cw;
                ci.height = ch;
                ci.faceCount = 1;
                ci.arraySize = 1;
                ci.mipCount = 1;
                ++swapchainCount;
                const Clock::time_point creating = Clock::now();
                const bool made = XR_SUCCEEDED(xrCreateSwapchain(session, &ci, &e.swapchain));
                qCInfo(lcXr).noquote() << "3D video: an eye's swapchain made" << cw << "x" << ch << "writable, in"
                                       << QString::number(std::chrono::duration<double, std::milli>(Clock::now() - creating).count(), 'f', 1) << "ms";
                if (made) {
                    e.direct = true;
                    uint32_t count = 0;
                    xrEnumerateSwapchainImages(e.swapchain, 0, &count, nullptr);
                    std::vector<XrSwapchainImageVulkan2KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
                    xrEnumerateSwapchainImages(e.swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(images.data()));
                    for (const XrSwapchainImageVulkan2KHR &image : images) {
                        e.images.push_back(image.image);
                    }
                } else {
                    e.swapchain = XR_NULL_HANDLE;
                    eyesDirectRefused = true;
                    qCInfo(lcXr) << "3D video: the runtime makes no swapchains the warp may write: the eyes go through images of their own";
                }
            }
            if (e.swapchain == XR_NULL_HANDLE) {
                XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
                ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
                ci.format = layer.format;
                ci.sampleCount = 1;
                ci.width = cw;
                ci.height = ch;
                ci.faceCount = 1;
                ci.arraySize = 1;
                ci.mipCount = 1;
                ++swapchainCount;
                if (!check(xrCreateSwapchain(session, &ci, &e.swapchain), "xrCreateSwapchain (3D, an eye)")) {
                    e.swapchain = XR_NULL_HANDLE;
                    return false;
                }
                uint32_t count = 0;
                xrEnumerateSwapchainImages(e.swapchain, 0, &count, nullptr);
                std::vector<XrSwapchainImageVulkan2KHR> images(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
                xrEnumerateSwapchainImages(e.swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(images.data()));
                for (const XrSwapchainImageVulkan2KHR &image : images) {
                    e.images.push_back(image.image);
                }
            }
            e.format = layer.format;
            e.swapWidth = int(cw);
            e.swapHeight = int(ch);
        }
        if (!e.direct && (e.image == VK_NULL_HANDLE || e.storage != kept->storage || e.width < int(cw) || e.height < int(ch))) {
            freeImageLater(e.image, e.memory);
            e.image = VK_NULL_HANDLE;
            e.memory = VK_NULL_HANDLE;
            if (!createImage(kept->storage, int(cw), int(ch), VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, e.image, e.memory)) {
                e.image = VK_NULL_HANDLE;
                return false;
            }
            e.storage = kept->storage;
            e.width = int(cw);
            e.height = int(ch);
        }
        if (scaled && (e.full == VK_NULL_HANDLE || e.fullStorage != kept->storage || e.fullWidth < kept->pictureWidth || e.fullHeight < kept->pictureHeight)) {
            // Made off the frame thread (a 4K one's memory took 5-7 ms); the eyes made at the old size stay shown
            // meanwhile. (Read back too while recording: a burst copies its crop.)
            const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | (video3dRecorder ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
            PendingPassImage &making = e.makingFull;
            if (making.made.valid()
                && (making.storage != kept->storage || making.width != kept->pictureWidth || making.height != kept->pictureHeight)) {
                orphanPassImages.push_back(std::move(making)); // (freed once made)
                making = PendingPassImage();
            }
            if (!making.made.valid()) {
                making.storage = kept->storage;
                making.width = kept->pictureWidth;
                making.height = kept->pictureHeight;
                making.made = std::async(std::launch::async, [this, storage = kept->storage, width = kept->pictureWidth, height = kept->pictureHeight, usage] {
                    std::pair<VkImage, VkDeviceMemory> made{VK_NULL_HANDLE, VK_NULL_HANDLE};
                    if (!createImageNow(storage, width, height, usage, made.first, made.second)) { // (no frame statistics from here)
                        made = {VK_NULL_HANDLE, VK_NULL_HANDLE};
                    }
                    return made;
                });
                return false;
            }
            if (making.made.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                return false;
            }
            const auto made = making.made.get();
            making = PendingPassImage();
            if (made.first == VK_NULL_HANDLE) {
                return false;
            }
            freeImageLater(e.full, e.fullMemory);
            e.full = made.first;
            e.fullMemory = made.second;
            e.fullStorage = kept->storage;
            e.fullWidth = kept->pictureWidth;
            e.fullHeight = kept->pictureHeight;
        }
    }
    // The film's box in the depth's pixels (none known: all of it).
    const QRect film = w.shiftRegion.isValid() ? w.shiftRegion : QRect(QPoint(0, 0), w.shiftSize);
    const bool floatImages = kept->storage == VK_FORMAT_R16G16B16A16_SFLOAT;
    const VkImageView picture = view(kept->image, kept->storage, VK_IMAGE_USAGE_STORAGE_BIT);
    if (picture == VK_NULL_HANDLE) {
        return false;
    }
    // A burst of the recording (RIFT_HOME_VIDEO3D_RECORD_BURST): this pair recorded from the card, over the crop.
    bool capture = false;
    if (video3dRecorder && video3dRecorder->dataWanted()) {
        static const int burstPairs = qEnvironmentVariableIntValue("RIFT_HOME_VIDEO3D_RECORD_BURST");
        if (burstArmed) {
            burstLeft = burstPairs;
            burstArmed = false;
            // The runtime's own picture of what is shown (the last composition observable: every layer as the runtime
            // drew it, one view), asked for as the burst begins, written beside the recording (black while the headset
            // is not worn). Off the frame thread: the runtime takes it from its next frame.
            if (burstPairs > 0 && runtimeApps && runtimeApps->canTakeScreenshot()) {
                const QString path = video3dRecorder->directory() + QStringLiteral("/runtime-%1.png").arg(video3dFrame);
                screenshotPool->start([apps = runtimeApps, recorder = video3dRecorder, path, stream = w.stream(), source = kept->id, frame = video3dFrame] {
                    const int64_t asked = Video3d::Recorder::steadyNowNs();
                    const bool taken = apps->takeScreenshot(path.toStdString(), std::chrono::seconds(5));
                    recorder->eventAt(asked, "runtime-shot", stream, source,
                                      {{"frame", double(frame)}, {"taken", taken ? 1 : 0}, {"ms", double(Video3d::Recorder::steadyNowNs() - asked) / 1e6}});
                });
            }
        }
        // (A pair only once its depth's data is recorded: the burst's pairs and the CPU's data one interval.)
        capture = burstLeft > 0 && video3dRecorder->dataRecorded(w.stream(), w.shiftId);
    } else {
        burstArmed = true;
    }
    QRect crop;
    QRect margin;
    if (capture) {
        static const QStringList asked = qEnvironmentVariable("RIFT_HOME_VIDEO3D_RECORD_CROP").split(QLatin1Char(','));
        const QRect whole(0, 0, kept->pictureWidth, kept->pictureHeight);
        crop = asked.size() == 4 ? QRect(asked[0].toInt(), asked[1].toInt(), asked[2].toInt(), asked[3].toInt())
                                 : QRect(kept->pictureWidth / 2 - 256, kept->pictureHeight / 2 - 256, 512, 512);
        crop = crop.intersected(whole);
        // Around it what its pixels depend on: the largest move (0.1 of the width each way at most), a gap's search,
        // the guide's and the colours' footprints.
        const int around = int(std::ceil(0.05f * float(kept->pictureWidth))) + 96 + 16;
        margin = crop.adjusted(-around, -16, around, 16).intersected(whole);
        capture = !crop.isEmpty();
    }
    // The shown eyes over the crop, every pair: the crop at the shown size and 4 shown pixels around it (the resample's
    // footprint), so every judged pair has both final eyes there.
    QRect shownCrop;
    if (capture) {
        const double sx = double(kept->shownWidth) / double(kept->pictureWidth), sy = double(kept->shownHeight) / double(kept->pictureHeight);
        shownCrop = QRect(QPoint(int(std::floor(crop.left() * sx)) - 4, int(std::floor(crop.top() * sy)) - 4),
                          QPoint(int(std::ceil((crop.right() + 1) * sx)) + 3, int(std::ceil((crop.bottom() + 1) * sy)) + 3))
                        .intersected(QRect(0, 0, kept->shownWidth, kept->shownHeight));
    }
    // The eyes whole as shown, and the window's other surfaces (shown over the video to both eyes): every so many pairs
    // of a burst (RIFT_HOME_VIDEO3D_RECORD_SHOWN_EVERY, default 10), its first included.
    static const int shownEvery = std::max(qEnvironmentVariableIsSet("RIFT_HOME_VIDEO3D_RECORD_SHOWN_EVERY")
                                               ? qEnvironmentVariableIntValue("RIFT_HOME_VIDEO3D_RECORD_SHOWN_EVERY")
                                               : 10,
                                           1);
    static const int burstPairs = qEnvironmentVariableIntValue("RIFT_HOME_VIDEO3D_RECORD_BURST");
    const bool shownToo = capture && (burstPairs - burstLeft) % shownEvery == 0;
    BurstCapture burst;
    burst.stream = w.stream();
    burst.colour = kept->id;
    const auto bytesPerPixel = [](VkFormat format) {
        return format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4;
    };
    const auto gridType = [](VkFormat format) {
        return format == VK_FORMAT_R16G16B16A16_SFLOAT ? Video3d::Recorder::GridType::F16 : Video3d::Recorder::GridType::U8;
    };
    // The parts copied so far wait for the eyes' fence whatever happens below (commands reading them may be recorded).
    const auto keepBurst = qScopeGuard([&] {
        if (!burst.parts.empty()) {
            burstsPending.push_back(std::move(burst));
        }
    });
    const auto copyImage = [&](const QByteArray &name, VkImage image, VkFormat format, const QRect &rect) {
        BurstPart part;
        part.name = name;
        part.type = gridType(format);
        part.width = rect.width();
        part.height = rect.height();
        part.channels = 4;
        if (!createHostBuffer(VkDeviceSize(rect.width()) * rect.height() * bytesPerPixel(format), part.buffer, true)) {
            return false;
        }
        barrier(image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = {rect.x(), rect.y(), 0};
        region.imageExtent = {uint32_t(rect.width()), uint32_t(rect.height()), 1};
        vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, part.buffer.buffer, 1, &region);
        burst.parts.push_back(std::move(part));
        return true;
    };
    for (int eye = 0; eye < 2; ++eye) {
        EyePicture &e = w.eyes[size_t(eye)];
        VkDescriptorSet set = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsai.descriptorPool = eyeDescriptorPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &warpSetLayout;
        uint32_t index = 0;
        XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (!check(xrAcquireSwapchainImage(e.swapchain, &acquireInfo, &index), "xrAcquireSwapchainImage (3D, an eye)")) {
            return false;
        }
        XrSwapchainImageWaitInfo imageWait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        imageWait.timeout = XR_INFINITE_DURATION;
        xrWaitSwapchainImage(e.swapchain, &imageWait);
        acquired.push_back(e.swapchain);
        const VkImage target = e.direct ? e.images[index] : e.image; // the eye as shown
        const VkImageView targetView = view(target, e.direct ? layer.format : e.storage, VK_IMAGE_USAGE_STORAGE_BIT);
        const VkImage warped = scaled ? e.full : target; // what the warp writes
        const VkImageView out = scaled ? view(e.full, e.fullStorage, VK_IMAGE_USAGE_STORAGE_BIT) : targetView;
        if (out == VK_NULL_HANDLE || targetView == VK_NULL_HANDLE || vkAllocateDescriptorSets(device, &dsai, &set) != VK_SUCCESS) {
            return false;
        }
        const VkDescriptorImageInfo images[2] = {{VK_NULL_HANDLE, picture, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, out, VK_IMAGE_LAYOUT_GENERAL}};
        const VkDescriptorBufferInfo shiftInfo{w.shift.buffer, 0, w.shift.size};
        VkWriteDescriptorSet writes[3] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
                                          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        for (uint32_t i = 0; i < 3; ++i) {
            writes[i].dstSet = set;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            if (i < 2) {
                writes[i].pImageInfo = &images[i];
            } else {
                writes[i].pBufferInfo = &shiftInfo;
            }
        }
        vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
        barrier(warped, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
        // Half the shift each way, as 0.1.2: each eye pixel's colour from along its row at the shift there.
        const ClassicWarpParams params{{kept->pictureWidth, kept->pictureHeight},
                                       {scaled ? kept->pictureWidth : int32_t(cw), scaled ? kept->pictureHeight : int32_t(ch)},
                                       {w.shiftSize.width(), w.shiftSize.height()},
                                       eye == 0 ? -0.5f : 0.5f};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, floatImages ? warpRgba16f : warpRgba8);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, warpPipelineLayout, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(cmd, warpPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
        vkCmdDispatch(cmd, (uint32_t(params.copySize[0]) + 15) / 16, (uint32_t(params.copySize[1]) + 15) / 16, 1);
        if (scaled) {
            // The full-size eye made the window's copy's size, as the window's own copy is made (resample.comp: an area
            // filter smaller, Lanczos-2 twice as big).
            barrier(e.full, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
            barrier(target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT);
            VkDescriptorSet scaleSet = VK_NULL_HANDLE;
            VkDescriptorSetAllocateInfo sai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            sai.descriptorPool = eyeDescriptorPool;
            sai.descriptorSetCount = 1;
            sai.pSetLayouts = &downsampleSetLayout;
            if (vkAllocateDescriptorSets(device, &sai, &scaleSet) != VK_SUCCESS) {
                return false;
            }
            const VkDescriptorImageInfo scaleImages[2] = {{VK_NULL_HANDLE, out, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, targetView, VK_IMAGE_LAYOUT_GENERAL}};
            VkWriteDescriptorSet scaleWrites[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
            for (uint32_t i = 0; i < 2; ++i) {
                scaleWrites[i].dstSet = scaleSet;
                scaleWrites[i].dstBinding = i;
                scaleWrites[i].descriptorCount = 1;
                scaleWrites[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                scaleWrites[i].pImageInfo = &scaleImages[i];
            }
            vkUpdateDescriptorSets(device, 2, scaleWrites, 0, nullptr);
            const DownsampleParams scale{{kept->pictureWidth, kept->pictureHeight},
                                         {kept->shownWidth, kept->shownHeight},
                                         kept->encoding,
                                         uint32_t(kept->scaleMode),
                                         kept->edges,
                                         kept->sharpen,
                                         {0.0f, 0.0f, 0.0f, 0.0f},
                                         {0.0f, 0.0f, 0.0f, 0.0f},
                                         {0.0f, 0.0f, 0.0f, 0.0f},
                                         0.0f,
                                         0.0f,
                                         {},
                                         {0.0f, 0.0f, 0.0f, 2.0f},
                                         {0.0f, 0.0f, 0.0f, 1.0f}};
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, floatImages ? downsampleRgba16f : downsampleRgba8);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, downsamplePipelineLayout, 0, 1, &scaleSet, 0, nullptr);
            vkCmdPushConstants(cmd, downsamplePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(scale), &scale);
            vkCmdDispatch(cmd, uint32_t(kept->shownWidth + 1 + 15) / 16, uint32_t(kept->shownHeight + 1 + 15) / 16, 1);
        }
        if (capture) {
            // This eye over the crop at the warp's size, and whole at the shown size (when made smaller or larger).
            const VkFormat warpedFormat = scaled ? e.fullStorage : (e.direct ? layer.format : e.storage);
            if (!copyImage(eye == 0 ? "left-warp" : "right-warp", warped, warpedFormat, crop)) {
                return false;
            }
            if (!shownCrop.isEmpty()
                && !copyImage(eye == 0 ? "left-shown-crop" : "right-shown-crop", target, e.direct ? layer.format : e.storage, shownCrop)) {
                return false;
            }
            // Whole as shown (made smaller or larger, or the warp's own): every so many pairs of a burst.
            if (shownToo
                && !copyImage(eye == 0 ? "left-shown" : "right-shown", target, e.direct ? layer.format : e.storage,
                              QRect(0, 0, kept->shownWidth, kept->shownHeight))) {
                return false;
            }
        }
        if (e.direct) {
            // OpenXR wants a colour swapchain image back in COLOR_ATTACHMENT_OPTIMAL.
            barrier(target, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);
            continue;
        }
        barrier(e.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        const VkImage swapchainImage = e.images[index];
        barrier(swapchainImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {cw, ch, 1};
        vkCmdCopyImage(cmd, e.image, VK_IMAGE_LAYOUT_GENERAL, swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        barrier(swapchainImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_MEMORY_READ_BIT);
    }
    w.eyesRect = {{0, 0}, {scaled ? kept->shownWidth : kept->pictureWidth, scaled ? kept->shownHeight : kept->pictureHeight}};
    w.eyesShown = true;
    ++w.pairsNow;
    if (capture) {
        // The picture over the margin, the shift the warp read (its own copy, as uploaded), what was recorded where.
        // The window's other surfaces, as they are (their full-size pictures; each shown at its place to both eyes: the
        // layer events), with this pair's whole eyes.
        bool othersCopied = true;
        int othersCount = 0;
        for (uint64_t other : shownToo ? w.others : std::vector<uint64_t>()) {
            const auto it = layers.find(other);
            if (it == layers.end() || !it->second.hasImage || it->second.passImage == VK_NULL_HANDLE || it->second.width <= 0 || it->second.height <= 0) {
                continue;
            }
            othersCopied = othersCopied
                && copyImage("surface-" + QByteArray::number(qulonglong(other)), it->second.passImage, it->second.storage,
                             QRect(0, 0, it->second.width, it->second.height));
            ++othersCount;
        }
        if (othersCopied && copyImage("picture", kept->image, kept->storage, margin)) {
            video3dRecorder->grid(w.stream(), kept->id, "shift-gpu", Video3d::Recorder::GridType::F32, w.shiftSize.width(), w.shiftSize.height(), 1,
                                  w.shift.mapped);
            video3dRecorder->event("burst", w.stream(), kept->id,
                                   {{"frame", double(video3dFrame)}, {"depth", double(w.shiftId)}, {"cropX", crop.x()}, {"cropY", crop.y()},
                                    {"cropWidth", crop.width()}, {"cropHeight", crop.height()}, {"marginX", margin.x()}, {"marginY", margin.y()},
                                    {"marginWidth", margin.width()}, {"marginHeight", margin.height()}, {"warpWidth", kept->pictureWidth},
                                    {"warpHeight", kept->pictureHeight}, {"shownWidth", kept->shownWidth}, {"shownHeight", kept->shownHeight},
                                    {"scaled", scaled ? 1 : 0}, {"float", floatImages ? 1 : 0}, {"encoding", double(kept->encoding)},
                                    {"scaleMode", kept->scaleMode}, {"edges", double(kept->edges)}, {"sharpen", kept->sharpen},
                                    {"eyeWidth", double(cw)}, {"eyeHeight", double(ch)}, {"direct", w.eyes[0].direct ? 1 : 0},
                                    {"shownToo", shownToo ? 1 : 0}, {"surfaces", othersCount}, {"shownCropX", shownCrop.x()},
                                    {"shownCropY", shownCrop.y()}, {"shownCropWidth", shownCrop.width()}, {"shownCropHeight", shownCrop.height()},
                                    {"filmLeft", film.left()}, {"filmTop", film.top()}, {"filmRight", film.right()}, {"filmBottom", film.bottom()}});
            burst.complete = true;
            --burstLeft;
        }
    }
    // Desk checks: the two eyes' pictures once, after a few seconds of 3D on a video (as sRGB pictures).
    static const QString dumpDir = qEnvironmentVariable("RIFT_HOME_TEST_VIDEO3D_DUMP");
    const auto recent = surfacePictures.find(w.surface);
    const bool video = recent != surfacePictures.end() && recent->second.size() >= 30; // 15 a second: a video's (not a page loading)
    static const int dumpEvery = qEnvironmentVariableIntValue("RIFT_HOME_TEST_VIDEO3D_DUMP_EVERY");
    const bool dumpDue = !dumped || (dumpEvery > 0 && Clock::now() >= dumpNext);
    if (!dumpDir.isEmpty() && dumpDue && !dumpPending && video && ++w.eyePairs >= 90) {
        dumpNext = Clock::now() + std::chrono::seconds(std::max(dumpEvery, 1));
        dumpDepth = w.lastDepth;
        dumpShift = w.lastShift;
        dumpRegion = w.lastRegion;
        dumpDepthSize = w.shiftSize;
        const VkDeviceSize bytes = VkDeviceSize(cw) * ch * (floatImages ? 8 : 4);
        dumpFloat = floatImages;
        dumpPq = layer.hdr.transfer == Color::LayerTransfer::Pq;
        dumpWhite = layer.hdr.referenceWhiteNits > 0.0f ? layer.hdr.referenceWhiteNits : 203.0f;
        freeHostBuffer(dumpLeft);
        freeHostBuffer(dumpRight);
        if (createHostBuffer(bytes, dumpLeft, true) && createHostBuffer(bytes, dumpRight, true)) {
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {cw, ch, 1};
            vkCmdCopyImageToBuffer(cmd, w.eyes[0].image, VK_IMAGE_LAYOUT_GENERAL, dumpLeft.buffer, 1, &copy);
            vkCmdCopyImageToBuffer(cmd, w.eyes[1].image, VK_IMAGE_LAYOUT_GENERAL, dumpRight.buffer, 1, &copy);
            VkMemoryBarrier toHost{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0, nullptr, 0, nullptr);
            dumpSize = QSize(int(cw), int(ch));
            dumpPending = true;
            dumpProbeSize = w.probeSize;
        }
    }
    return true;
}

void XrCompositor::Impl::readVideo3dProbes()
{
    for (auto &[windowId, w] : video3dWindows) {
        w.probed = false;
        // This frame's probes, in the order they were made (two pictures in one frame: both, the older first).
        std::vector<Video3dWindow::ProbeSlot *> made;
        for (Video3dWindow::ProbeSlot &slot : w.probeSlots) {
            if (slot.pending) {
                made.push_back(&slot);
            }
        }
        std::sort(made.begin(), made.end(), [](const auto *a, const auto *b) {
            return a->id < b->id;
        });
        for (Video3dWindow::ProbeSlot *slot : made) {
            slot->pending = false;
            if (!w.worker || !slot->buffer.mapped) {
                continue;
            }
            Video3d::DepthWorker::Picture picture;
            picture.width = slot->size.width();
            picture.height = slot->size.height();
            picture.id = slot->id;
            picture.stream = w.stream();
            if (video3dRecorder) {
                video3dRecorder->event("probe-read", picture.stream, picture.id);
            }
            const auto *bytes = static_cast<const uint8_t *>(slot->buffer.mapped);
            // (Plain loads from the card's write-combined memory: about a millisecond. Read faster (cached memory, or
            // streaming loads), the depth model and the eyes started that much earlier in the frame, and met the
            // runtime's own work on the card more often: 10 to 19 of its frames each 10 s a millisecond or more late, 0
            // to 8 as it is. To come back to with the model's start timed against the runtime's frame.)
            picture.rgba.assign(bytes, bytes + size_t(picture.width) * picture.height * 4);
            if (dumpPending && dumpProbeSize == slot->size) {
                dumpProbe = picture.rgba;
            }
            w.worker->submit(std::move(picture));
        }
    }
    if (dumpPending) {
        dumpPending = false;
        dumped = true;
        // Saved on another thread (two full pictures to PNG: a second or two).
        const auto bytesOf = [](const HostBuffer &buffer) {
            const auto *data = static_cast<const uint8_t *>(buffer.mapped);
            return std::vector<uint8_t>(data, data + buffer.size);
        };
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("HHmmss"));
        screenshotPool->start([left = bytesOf(dumpLeft), right = bytesOf(dumpRight), probe = dumpProbe, probeSize = dumpProbeSize, size = dumpSize,
                               floats = dumpFloat, pq = dumpPq, white = dumpWhite, depth = dumpDepth, shift = dumpShift, region = dumpRegion, depthSize = dumpDepthSize, stamp] {
            const QString dir = qEnvironmentVariable("RIFT_HOME_TEST_VIDEO3D_DUMP");
            QDir().mkpath(dir);
            const auto save = [&](const std::vector<uint8_t> &bytes, const QString &plainName) {
                const QString name = stamp + QLatin1Char('-') + plainName;
                if (!floats) {
                    QImage(bytes.data(), size.width(), size.height(), size.width() * 4, QImage::Format_RGBA8888).copy().save(dir + QLatin1Char('/') + name);
                    return;
                }
                // Float values: linear light (1.0 SDR's white), or PQ; as sRGB, highlights clipped.
                const auto *half = reinterpret_cast<const qfloat16 *>(bytes.data());
                QImage image(size, QImage::Format_RGBA8888);
                for (int y = 0; y < size.height(); ++y) {
                    uchar *line = image.scanLine(y);
                    for (int x = 0; x < size.width(); ++x) {
                        for (int c = 0; c < 4; ++c) {
                            float v = float(half[(size_t(y) * size.width() + x) * 4 + c]);
                            if (c < 3) {
                                if (pq) {
                                    const float e = std::pow(std::clamp(v, 0.0f, 1.0f), 1.0f / 78.84375f);
                                    v = 10000.0f * std::pow(std::max(e - 0.8359375f, 0.0f) / (18.8515625f - 18.6875f * e), 1.0f / 0.1593017578125f) / white;
                                }
                                v = std::clamp(v, 0.0f, 1.0f);
                                v = v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
                            }
                            line[x * 4 + c] = uchar(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
                        }
                    }
                }
                image.save(dir + QLatin1Char('/') + name);
            };
            save(left, QStringLiteral("video3d-left.png"));
            save(right, QStringLiteral("video3d-right.png"));
            if (!probe.empty()) {
                QImage(probe.data(), probeSize.width(), probeSize.height(), probeSize.width() * 4, QImage::Format_RGBA8888)
                    .copy()
                    .save(dir + QLatin1Char('/') + stamp + QStringLiteral("-video3d-probe.png"));
            }
            // The depth the eyes were made with: nearness, nearest white (its own range).
            if (!depth.empty() && size_t(depthSize.width()) * depthSize.height() == depth.size()) {
                const auto [lo, hi] = std::minmax_element(depth.begin(), depth.end());
                QImage image(depthSize, QImage::Format_Grayscale8);
                for (int y = 0; y < depthSize.height(); ++y) {
                    for (int x = 0; x < depthSize.width(); ++x) {
                        const float v = (depth[size_t(y) * depthSize.width() + x] - *lo) / std::max(*hi - *lo, 1e-6f);
                        image.scanLine(y)[x] = uchar(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
                    }
                }
                image.save(dir + QLatin1Char('/') + stamp + QStringLiteral("-video3d-depth.png"));
            }
            // Its shift: red in front of the window, blue behind it (the most either way: full colour); how much of the
            // picture and of its edges stands in front of the window.
            if (!shift.empty() && size_t(depthSize.width()) * depthSize.height() == shift.size()) {
                const auto [lo, hi] = std::minmax_element(shift.begin(), shift.end());
                const float most = std::max({-*lo, *hi, 1e-6f});
                QImage image(depthSize, QImage::Format_RGB888);
                int front = 0, edgeFront = 0, edges = 0;
                const int w = depthSize.width(), h = depthSize.height();
                for (int y = 0; y < h; ++y) {
                    uchar *row = image.scanLine(y);
                    for (int x = 0; x < w; ++x) {
                        const float v = shift[size_t(y) * w + x] / most;
                        const uchar grey = 128;
                        row[3 * x] = uchar(std::clamp(grey + (v < 0.0f ? -v * 127.0f : -v * 128.0f), 0.0f, 255.0f));
                        row[3 * x + 1] = uchar(std::clamp(grey - std::abs(v) * 128.0f, 0.0f, 255.0f));
                        row[3 * x + 2] = uchar(std::clamp(grey + (v > 0.0f ? v * 127.0f : v * 128.0f), 0.0f, 255.0f));
                        const bool inFront = shift[size_t(y) * w + x] < -0.0005f; // (a twentieth of a percent of the width)
                        front += inFront;
                        if (x == 0 || y == 0 || x == w - 1 || y == h - 1) {
                            ++edges;
                            edgeFront += inFront;
                        }
                    }
                }
                image.save(dir + QLatin1Char('/') + stamp + QStringLiteral("-video3d-shift.png"));
                qCInfo(lcXr).noquote() << QStringLiteral("3D video: the shift %1 to %2 %% of the width; in front of the window %3 %% of the picture, %4 %% of its edges; its video's box %5,%6 %7x%8 of %9x%10")
                                              .arg(*lo * 100.0f, 0, 'f', 2).arg(*hi * 100.0f, 0, 'f', 2)
                                              .arg(100.0 * front / double(w * h), 0, 'f', 1).arg(100.0 * edgeFront / double(std::max(edges, 1)), 0, 'f', 1)
                                              .arg(region.x()).arg(region.y()).arg(region.width()).arg(region.height()).arg(w).arg(h);
            }
            qCInfo(lcXr).noquote() << "3D video: left and right pictures saved in" << dir;
        });
        freeHostBuffer(dumpLeft);
        freeHostBuffer(dumpRight);
    }
}

void XrCompositor::Impl::frame(LayerBridge &bridge, const Options &options)
{
    XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState frameState{XR_TYPE_FRAME_STATE};
    if (!check(xrWaitFrame(session, &waitInfo, &frameState), "xrWaitFrame")) {
        return;
    }
    XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
    if (!check(xrBeginFrame(session, &beginInfo), "xrBeginFrame")) {
        return;
    }
    const auto msSince = [](Clock::time_point from) {
        return std::chrono::duration<double, std::milli>(Clock::now() - from).count();
    };
    const Clock::time_point frameStart = Clock::now();
    // RIFT_HOME_LOG_FRAME_GAPS: when the runtime let a frame come late (a stall anywhere: the GPU, the runtime, here).
    static const bool logGaps = qEnvironmentVariableIntValue("RIFT_HOME_LOG_FRAME_GAPS") == 1;
    if (logGaps && lastFrameStart != Clock::time_point() && frameStart - lastFrameStart > std::chrono::milliseconds(40)) {
        qCInfo(lcXr).noquote() << "frame gap:" << QString::number(msSince(lastFrameStart), 'f', 1) << "ms since the last frame began";
    }
    // A frame half a refresh late or more (90 a second: 11.1 ms apart): the windows' depth models told (they make their
    // pictures smaller if they cannot keep up as well: a single card shared with the frames).
    if (lastFrameStart != Clock::time_point() && frameStart - lastFrameStart > std::chrono::microseconds(16700)) {
        for (auto &[windowId, w] : video3dWindows) {
            if (w.worker && w.kind == Video3d::PictureKind::Flat) {
                w.worker->frameLate();
            }
        }
    }
    lastFrameStart = frameStart;

    LayerBridge::Frame taken = bridge.take();
    bridgeForStatus = &bridge;
    const Clock::time_point destroyStart = Clock::now();
    holdReplacedSurfaces(bridge, taken); // (destroys the layers of the surfaces gone, or holds them a little)
    pruneImports(taken); // the last frame's copies are done (waited for): no import is in use
    destroyTime.add(msSince(destroyStart));
    frameImportMs = 0.0;
    double imageWaitMs = 0.0;
    double recordMs = 0.0;
    if (!visualsUploaded) {
        uploadVisuals(taken);
    }
    std::erase_if(retiredEnvironmentJobs, [](const std::shared_ptr<EnvironmentJob> &job) {
        std::lock_guard lock(job->mutex);
        return job->finished;
    });
    if (environmentJob) {
        // A room built from a new photo (Settings): shown from this frame.
        std::lock_guard lock(environmentJob->mutex);
        if (environmentJob->done) {
            if (!environmentJob->room.isNull()) {
                environmentPanorama = environmentJob->panorama;
                pendingRoomScene = environmentJob->room.scene;
                roomSceneChanged = true;
                destroyLayer(kEnvironmentLayer); // its size or kind may differ
                taken.buffers[kEnvironmentLayer] = roomBuffer(environmentJob->room);
            }
            environmentJob->done = false;
            environmentJob->room = RoomImage();
        }
    }
    takePaintedArt();
    for (auto &[id, art] : pendingArt) {
        taken.buffers[id] = std::move(art);
    }
    pendingArt.clear();
    waitEyeWork(); // the last frame's 3D eyes done: nothing they read is changed or freed now
    updateVideo3d(bridge, taken); // windows' 3D: before this frame's copies (their probes and right eyes)
    if (liveRoom) {
        // The motion between its frames (a camera on the headset): what it is, measured from the head's turns.
        const auto now = Clock::now();
        for (const LiveRoomMotion &motion : liveRoom->takeMotion()) {
            if (motion.calibrationKey != liveMotionKey || motion.width != liveMotionWidth || motion.captured != liveMotionCaptured) {
                liveMotion.clear();
                liveRecent.clear();
                liveMotionKey = motion.calibrationKey;
                liveMotionWidth = motion.width;
                liveMotionCaptured = motion.captured;
            }
            if (motion.quality >= 0.3f && liveOnHeadset) {
                liveMotion.push_back({motion.previous, motion.arrived, motion.dx, motion.dy});
            }
        }
        while (!liveMotion.empty() && now - liveMotion.front().current > std::chrono::seconds(20)) {
            liveMotion.erase(liveMotion.begin());
        }
        measureLiveRoom();
        if (liveSurrounding && liveSurrounding->image.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            const QImage surround = liveSurrounding->image.get();
            if (!surround.isNull()) {
                taken.buffers[kLiveSurroundLayer] = imageBuffer(surround, true);
                liveSurroundPose = liveSurrounding->camera;
            }
            liveSurrounding.reset();
        }
        // A live room's newest picture, copied this frame, and where it shows: where the camera looked when it was taken
        // (its age and lens as measured, else as the source says).
        if (liveQuad && !livePictureStale && now - livePictureAt > std::chrono::seconds(1)) {
            // None for a second (the source lost, its port taken): hidden rather than left frozen in the room (its
            // message says why); the glow around stays.
            livePictureStale = true;
            qCInfo(lcXr) << "live room: no picture for a second: hidden until the next";
        }
        if (std::optional<LiveRoomPicture> picture = liveRoom->takePicture(); picture && picture->width > 0 && picture->height > 0) {
            if (liveViewStarting) {
                liveViewStarting.reset();
                hintUntil.reset(); // its "Starting" notice goes with its first picture
                qCInfo(lcXr) << "live view: its first picture";
            }
            livePictureAt = now;
            livePictureStale = false;
            liveOnHeadset = picture->onHeadset;
            const auto measured = picture->onHeadset ? liveMeasured.find(picture->calibrationKey) : liveMeasured.end();
            const bool known = measured != liveMeasured.end() && measured->second.samples > 0;
            // The frames' motion only while this camera and mode are being measured.
            if (const bool measuring = picture->onHeadset && !known; measuring != liveMeasuringWanted) {
                liveMeasuringWanted = measuring;
                liveRoom->setMeasuring(measuring);
            }
            const float ageMs = known ? measured->second.delayMs : picture->ageMs;
            const float fov = known && !picture->lensKnown ? measured->second.fovDegrees : picture->fovDegrees;
            liveLens = picture->lensKnown ? std::optional(picture->fovDegrees) : std::nullopt;
            const float aspect = float(picture->width) / float(picture->height);
            std::optional<Spatial::Pose> camera;
            std::optional<Spatial::Pose> headThen, headLocated; //!< recorded: the head as placed by, as the runtime located it
            if (options.deskView) {
                camera = Spatial::Pose{}; // the desk view's own front
            } else if (picture->onHeadset) {
                // Where the head was when it was taken: its stamp where it has one (each frame by its own, however late
                // it came), else its arrival less its age.
                // Its moment on the head poses' clock (liveRoom.clockMs: how far that clock is off the camera's stamps,
                // as calibrated; 0 unless set).
                const double clockMs = std::clamp(options.liveRoom.value(QStringLiteral("clockMs")).toDouble(0.0), -60.0, 60.0);
                const Clock::time_point taken = picture->moment() - std::chrono::microseconds(int64_t(ageMs * 1000.0f))
                    + std::chrono::microseconds(int64_t(clockMs * 1000.0));
                camera = liveHeads.at(taken);
                headThen = camera;
                // The runtime's own pose for that moment (its tracking's history, not a prediction made before it): placed
                // by it with liveRoom.poses "runtime"; recorded beside the one placed by.
                const bool runtimePoses = options.liveRoom.value(QStringLiteral("poses")).toString() == QLatin1String("runtime");
                if (livePlacedRecord || runtimePoses) {
                    if (const std::optional<XrTime> at = runtimeTime(taken)) {
                        XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
                        if (XR_SUCCEEDED(xrLocateSpace(viewSpace, space, *at, &location))
                            && (location.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
                            headLocated = toPose(location.pose);
                        }
                    }
                }
                if (runtimePoses && headLocated) {
                    camera = headLocated;
                }
                // How the camera sits on the headset: as its source measured it, else its settings' tilt (degrees, + up):
                // its picture where it looked.
                // (Its measure is used only when asked, liveRoom.useMeasuredMount: in a real room the processor's fit read
                // the near desk's and far walls' different shifts as a tilt, a few degrees off.)
                // A calibrated mount first (liveRoom.mount: [x, y, z, w], camera = head * mount, OpenXR axes: as
                // calibrated from what the camera saw, its own tool).
                const QJsonArray calibrated = options.liveRoom.value(QStringLiteral("mount")).toArray();
                const bool useCalibrated = calibrated.size() == 4;
                const bool useMeasured = !useCalibrated && options.liveRoom.value(QStringLiteral("useMeasuredMount")).toBool(false);
                const auto unit = [](double x, double y, double z, double w) {
                    const double n = std::max(std::sqrt(x * x + y * y + z * z + w * w), 1e-9);
                    return Spatial::Quat{float(x / n), float(y / n), float(z / n), float(w / n)};
                };
                const Spatial::Quat tilt = useCalibrated
                    ? unit(calibrated.at(0).toDouble(), calibrated.at(1).toDouble(), calibrated.at(2).toDouble(), calibrated.at(3).toDouble(1.0))
                    : picture->mount && useMeasured
                    ? Spatial::Quat{(*picture->mount)[0], (*picture->mount)[1], (*picture->mount)[2], (*picture->mount)[3]}
                    : Spatial::Quat::fromPitch(Spatial::radians(float(std::clamp(options.liveRoom.value(QStringLiteral("tilt")).toDouble(0.0), -30.0, 30.0))));
                if (useCalibrated != liveMountCalibrated) {
                    liveMountCalibrated = useCalibrated;
                    if (useCalibrated) {
                        qCInfo(lcXr).noquote() << "live room: the camera's place on the headset as calibrated (liveRoom.mount)";
                    }
                }
                if (const auto used = useMeasured ? picture->mount : std::nullopt; used != liveMountUsed) {
                    liveMountUsed = used;
                    qCInfo(lcXr).noquote() << "live room: the camera's place on the headset" << (used ? "as measured by its source" : "from the settings' tilt");
                }
                if (camera) {
                    // Where the camera was: on the headset's front (liveRoom.cameraOffset), turned there by its mount. Its
                    // picture shows the room from there: the head turns about the neck, so the camera moves as it turns
                    // (about 0.19 m a radian), and the room's content shifts in its picture by more than the turn alone
                    // (7 to 19 % more, measured in real rooms).
                    const Spatial::Vec3 offset = liveCameraOffset(options.liveRoom);
                    if (!liveCameraOffsetUsed || (offset - *liveCameraOffsetUsed).length() > 1e-6f) {
                        liveCameraOffsetUsed = offset;
                        qCInfo(lcXr).noquote() << QStringLiteral("live room: the camera seen from its place on the headset, %1, %2, %3 m from the eyes' middle (x right, y up, z back)")
                                                      .arg(double(offset.x), 0, 'f', 3)
                                                      .arg(double(offset.y), 0, 'f', 3)
                                                      .arg(double(offset.z), 0, 'f', 3);
                    }
                    camera = Spatial::headsetCamera(*camera, offset, tilt);
                    liveCaptureCamera = camera->orientation;
                    liveCapturePosition = camera->position;
                }
                liveMount = tilt;
                // Its rows read one after another (a rolling shutter, 17 ms): the head's turn from its top row's moment to
                // its bottom row's, for the GPU to take each row back where the middle row's pose shows it (in strips, their
                // seams opened in fast turns).
                liveRowsTurn = {};
                if (std::abs(picture->readoutMs) >= 1.0f && picture->lens) {
                    const auto middle = picture->moment() - std::chrono::microseconds(int64_t(ageMs * 1000.0f));
                    const auto half = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(picture->readoutMs / 2.0));
                    const std::optional<Spatial::Pose> top = liveHeads.at(middle - half), bottom = liveHeads.at(middle + half);
                    if (top && bottom) {
                        const Spatial::Vec3 r = tilt.conjugate().rotate(Spatial::turnBetween(top->orientation, bottom->orientation)); // in the camera's axes
                        liveRowsTurn = {r.x, -r.y, -r.z}; // the head's axes (y up, z back) as the camera's (y down, z forward)
                    }
                }
                if (livePlacedRecord && camera) {
                    const auto ns = [](Clock::time_point t) {
                        return qint64(std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count());
                    };
                    const Spatial::Quat &q = camera->orientation;
                    // Beside the camera's turn: the head it was placed by, the runtime's own pose for that moment, the
                    // camera's place (empty where there is none).
                    const auto pose = [](const std::optional<Spatial::Pose> &p) {
                        return p ? QStringLiteral("%1,%2,%3,%4,%5,%6,%7")
                                       .arg(double(p->orientation.x), 0, 'f', 6)
                                       .arg(double(p->orientation.y), 0, 'f', 6)
                                       .arg(double(p->orientation.z), 0, 'f', 6)
                                       .arg(double(p->orientation.w), 0, 'f', 6)
                                       .arg(double(p->position.x), 0, 'f', 5)
                                       .arg(double(p->position.y), 0, 'f', 5)
                                       .arg(double(p->position.z), 0, 'f', 5)
                                 : QStringLiteral(",,,,,,");
                    };
                    livePlacedRecord->write(QStringLiteral("%1,%2,%3,%4,%5,%6,%7,%8,%9,%10,%11,%12,%13,%14,%15,%16\n")
                                                .arg(ns(now))
                                                .arg(picture->captured ? ns(*picture->captured) : 0)
                                                .arg(ns(picture->arrived))
                                                .arg(double(ageMs), 0, 'f', 2)
                                                .arg(double(fov), 0, 'f', 2)
                                                .arg(double(q.x), 0, 'f', 6)
                                                .arg(double(q.y), 0, 'f', 6)
                                                .arg(double(q.z), 0, 'f', 6)
                                                .arg(double(q.w), 0, 'f', 6)
                                                .arg(picture->width)
                                                .arg(picture->calibrationKey)
                                                .arg(pose(headThen), pose(headLocated))
                                                .arg(double(camera->position.x), 0, 'f', 5)
                                                .arg(double(camera->position.y), 0, 'f', 5)
                                                .arg(double(camera->position.z), 0, 'f', 5)
                                                .toUtf8());
                }
            } else {
                camera = layout.home();
            }
            if (camera) {
                // From where the camera was when it took it, its distance before it: the picture shows the room as seen
                // from there, so what is at that distance is placed where it is, however the head had moved. (Placed
                // from the home spot instead, the camera's own move as the head turned was left out, and the room slid
                // against the windows by 7 to 19 % of every turn.)
                const Spatial::Pose placed = *camera;
                // Far away (30 m: to the eyes, as far as the horizon; nothing else is shown).
                const float pictureDistance = 30.0f;
                liveQuad = Spatial::liveViewQuad(placed, fov, aspect, pictureDistance, picture->rollDegrees);
                if (!picture->onHeadset) {
                    liveQuad->width *= picture->scale;
                    liveQuad->height *= picture->scale;
                }
                auto buffer = picture->p010 ? p010Buffer(std::move(picture->rgba), picture->width, picture->height, picture->hdrMaxNits,
                                                         picture->hdrMaxFallNits)
                    : picture->nv12         ? nv12Buffer(std::move(picture->rgba), picture->width, picture->height)
                                            : rgbaBuffer(std::move(picture->rgba), picture->width, picture->height, picture->stride);
                if (!picture->feathered && !picture->nv12 && !picture->p010) {
                    buffer->drmFormat = DRM_FORMAT_XBGR8888; // opaque
                    buffer->alpha = false;
                }
                taken.buffers[kLiveRoomLayer] = std::move(buffer);
                liveDistance = pictureDistance;
                liveSharpen = picture->sharpen;
                liveLensRemap = picture->lens;
                // Around it: black, or its glow (liveRoom.viewAround).
                liveGlow = options.liveRoom.value(QStringLiteral("viewAround")).toString() == QLatin1String("glow");
                // Its surround, made again from this picture when the last one is done (soft: 15 a second is plenty).
                if (liveGlow && !liveSurrounding && now - liveSurroundStarted >= std::chrono::milliseconds(66)) {
                    liveSurroundStarted = now;
                    const QImage frame = picture->nv12 || picture->p010 ? picture->thumbnail
                                                       : QImage(reinterpret_cast<const uchar *>(taken.buffers[kLiveRoomLayer]->pixels.constData()),
                                                                picture->width, picture->height, picture->stride, QImage::Format_RGBA8888_Premultiplied);
                    const float span = 2.0f * std::atan(liveQuad->width / 2.0f / std::max(liveDistance, 0.1f)) * 180.0f / float(M_PI);
                    liveSurrounding = LiveSurround{std::async(std::launch::async,
                                                              [small = frame.scaled(160, 120, Qt::KeepAspectRatio, Qt::SmoothTransformation), span] {
                                                                  return liveViewGlow(small, span, 25.0f, 512); // its edges' colours, fading out
                                                              }),
                                                   Spatial::Pose{liveQuad->pose.orientation, liveQuad->pose.transform({0.0f, 0.0f, liveDistance})}};
                }
            }
        }
        if (const QString message = liveRoom->takeMessage(); !message.isEmpty()) {
            qCInfo(lcXr).noquote() << "live room:" << message;
            showHint(liveView ? QStringLiteral("Camera") : QStringLiteral("Room"), message, 6);
        }
        if (liveViewStarting && now - *liveViewStarting > std::chrono::seconds(5)) {
            liveViewStarting.reset();
            showHint(QStringLiteral("Camera"), QStringLiteral("No picture yet. Is the camera on? Home or the dock's button goes back."), 8);
        }
    }
    sizeStates.clear();
    for (const WindowPlacement &window : taken.windows) {
        sizeStates[window.windowId] = {window.fullscreen, window.maximized};
        // The app's own minimize button: hidden in the room (Home's running apps bring it back).
        int &seen = minimizeSeen[window.windowId];
        if (window.minimizeRequests > seen) {
            seen = window.minimizeRequests;
            layout.setMinimized(window.windowId, true);
            qCInfo(lcXr) << "window" << window.windowId << "minimized (its own button)";
        }
    }
    // Home's running apps: the open windows, in the order they opened.
    runningWindows.clear();
    for (const WindowPlacement &window : taken.windows) {
        const auto placed = layout.windows().find(window.windowId);
        runningWindows.push_back({window.windowId, QString::fromStdString(window.title), window.appId,
                           placed != layout.windows().end() && placed->second.minimized});
    }
    std::sort(runningWindows.begin(), runningWindows.end(), [](const RunningWindow &a, const RunningWindow &b) {
        return a.windowId < b.windowId;
    });
    // Then the other VR apps connected to the runtime: a card each, brought in front when tapped.
    if (runtimeApps) {
        for (const VrApp &app : runtimeApps->apps()) {
            runningWindows.push_back({0, QString::fromStdString(app.name), std::string(), false, app.id, true});
        }
    }

    // Copies: only buffers the client's GPU has finished (never wait for a client).
    std::vector<std::unique_ptr<BufferHandoff>> done;
    std::vector<std::pair<VkImage, VkDeviceMemory>> imports;
    std::vector<XrSwapchain> acquired;
    bool recording = false;
    // Windows out of view (minimised, hidden behind a film in cinema, faded out under Home): their newest buffer waits,
    // not copied, until they show again (many copies at once cost a frame now and then).
    std::set<uint64_t> outOfView;
    const int cinemaNow = layout.cinemaWindow();
    for (const WindowPlacement &window : taken.windows) {
        const auto placed = layout.windows().find(window.windowId);
        const bool hidden = (placed != layout.windows().end() && placed->second.minimized) || homeFade > 0.99f
            || (cinemaNow && !shownInCinema(window.windowId) && cinemaFade > 0.99f) || liveViewFade > 0.99f;
        if (hidden && !options.viewLocked) {
            for (const SurfacePlacement &surface : window.surfaces) {
                outOfView.insert(surface.surfaceId);
            }
        }
    }
    // Where each surface sits in its window's visible geometry: the pass rounds the window's corners there.
    std::map<uint64_t, SurfaceGeometry> geometries;
    for (const WindowPlacement &window : taken.windows) {
        // Its main surface, what its numbers describe: its video's (a browser's over its page, larger than it in
        // fullscreen: the page is 8-bit, the video HDR), else its largest.
        uint64_t largest = 0;
        long long largestArea = -1;
        bool largestVideo = false;
        const long long windowArea = (long long)window.width * window.height;
        const auto spatial = layout.windows().find(window.windowId);
        const bool vibrant = spatial != layout.windows().end() && spatial->second.vibrant && shapesFor(spatial->second);
        for (const SurfacePlacement &surface : window.surfaces) {
            if (surface.clipped) {
                geometries[surface.surfaceId] = {surface.x, surface.y, window.width, window.height, surface.width, surface.height, vibrant};
                const long long area = (long long)surface.width * surface.height;
                const bool video = area * 10 >= windowArea && videoLayer(surface.surfaceId);
                if (video > largestVideo || (video == largestVideo && area > largestArea)) {
                    largest = surface.surfaceId;
                    largestArea = area;
                    largestVideo = video;
                }
            }
        }
        if (const auto framed = chrome.find(window.windowId); framed != chrome.end()) {
            framed->second.mainSurface = largest;
        }
    }
    std::set<uint64_t> copiedNow;
    // A live picture in front of the eyes: turned back by how the head turned since it was taken, for when this frame is
    // shown (the room in it stays where it is while the head turns; its frame stays in front of the eyes).
    const bool liveFront = liveRoom && liveView && liveOnHeadset && liveCaptureCamera.has_value();
    if (liveFront) {
        if (const auto live = layers.find(kLiveRoomLayer); live != layers.end()) {
            std::array<float, 4> turn{0.0f, 0.0f, 0.0f, 1.0f};
            XrSpaceLocation at{XR_TYPE_SPACE_LOCATION};
            if (XR_SUCCEEDED(xrLocateSpace(viewSpace, options.deskView ? viewSpace : space, frameState.predictedDisplayTime, &at))
                && (at.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
                // A backdrop's picture is shown square to the eyes (an upright window at the back): its rays are the
                // head's, the camera's own turn on the headset (its roll) taken out inside the picture, not by turning it.
                const Spatial::Quat head = options.deskView ? Spatial::Quat{} : toPose(at.pose).orientation;
                // Level, looking where @p look looks (none: straight up or down).
                const auto levelOf = [](const Spatial::Quat &look) -> std::optional<Spatial::Quat> {
                    const Spatial::Vec3 forward = look.rotate({0.0f, 0.0f, -1.0f});
                    const Spatial::Vec3 right = forward.cross({0.0f, 1.0f, 0.0f});
                    if (right.length() <= 0.2f) {
                        return std::nullopt;
                    }
                    const Spatial::Vec3 x = right.normalized();
                    return Spatial::Quat::fromBasis(x, x.cross(forward).normalized(), forward * -1.0f);
                };
                Spatial::Quat now = head * liveMount;
                if (!options.deskView) {
                    // A window in follow mode, placed in the room where the head looked when the picture was taken, level
                    // (as the room's windows are, however the head leans); the room in it as the camera saw it, level too.
                    // In the room, the runtime turns it for every frame shown as the head moves on, as it turns the windows;
                    // in front of the eyes it was turned only with each new picture (56 a second on a 90 Hz display: every
                    // third frame it moved with the head and back, a shudder as the head turned slowly).
                    if (const auto level = levelOf(*liveCaptureCamera * liveMount.conjugate())) {
                        liveViewLevel = *level;
                    }
                    now = liveViewLevel;
                    live->second.viewPose = Spatial::Pose{liveViewLevel, liveCapturePosition + liveViewLevel.rotate({0.0f, 0.0f, -liveDistance})};
                } else {
                    // The desk view: in front of its own view, where it looks, level.
                    if (const auto level = levelOf(head)) {
                        liveViewFacing = head.conjugate() * *level;
                    }
                    now = head * liveViewFacing;
                    live->second.viewPose.reset();
                }
                Spatial::Quat q = liveCaptureCamera->conjugate() * now; // the shown rays into the taken ones (head axes)
                // Desk checks of its direction (RIFT_HOME_TEST_LIVE_VIEW): "inverse", "off".
                static const QString testView = qEnvironmentVariable("RIFT_HOME_TEST_LIVE_VIEW");
                if (testView == QLatin1String("inverse")) {
                    q = q.conjugate();
                } else if (testView == QLatin1String("off")) {
                    q = Spatial::Quat{};
                }
                turn = {q.x, -q.y, -q.z, q.w}; // in the camera's axes (y down, z forward)
            }
            live->second.view = turn;
        }
    }
    // At most kNewSwapchainsAFrame new swapchains a frame, those holdReplacedSurfaces() made counted: the others'
    // pictures wait a frame, as a picture whose client GPU work is not done.
    const int swapchainsBefore = frameSwapchainsStart;
    for (uint64_t id : shmImagesGone) {
        bridge.resetShmConsumed(id);
    }
    shmImagesGone.clear();
    for (auto &[id, buffer] : taken.buffers) {
        if (outOfView.contains(id) && layers.contains(id) && layers.at(id).hasImage) {
            ++skipped;
            bridge.putBack(id, std::move(buffer)); // the newest waits (an older one is let go)
            continue;
        }
        if (buffer->acquireFence >= 0 && !fenceSignalled(buffer->acquireFence)) {
            ++deferred;
            bridge.putBack(id, std::move(buffer));
            continue;
        }
        const std::optional<Target> target = chooseTarget(buffer->plan, buffer->drmFormat, swapchainFormats, buffer->kind == BufferHandoff::Kind::Shm);
        if (!target) {
            ++notShown;
            if (warned.insert(id).second) {
                qCWarning(lcXr).noquote() << "surface" << id << "not shown yet:" << Graphics::drmFormatName(buffer->drmFormat)
                                          << buffer->plan.toString();
            }
            done.push_back(std::move(buffer));
            continue;
        }
        // A client's shm picture carrying only what changed, but no kept picture of that size to put it onto (a new layer,
        // a new size): not shown; the whole picture asked for again (its window's current buffers published again).
        if (buffer->kind == BufferHandoff::Kind::Shm && !buffer->shmDamage.isEmpty()) {
            const auto kept = layers.find(id);
            if (kept == layers.end() || kept->second.sourceImage == VK_NULL_HANDLE || kept->second.sourceFormat != target->source
                || kept->second.sourceWidth != buffer->width || kept->second.sourceHeight != buffer->height) {
                bridge.resetShmConsumed(id);
                for (const WindowPlacement &w : taken.windows) {
                    for (const SurfacePlacement &surface : w.surfaces) {
                        if (surface.surfaceId == id) {
                            PointerEvent e;
                            e.type = PointerEvent::Type::Redraw;
                            e.windowId = w.windowId;
                            bridge.sendInput(e);
                        }
                    }
                }
                done.push_back(std::move(buffer));
                continue;
            }
        }
        // Memory not imported yet (a new window's buffers, a new video's frames): imported on the Importer's thread
        // (asked for when the app attached it, or now), its picture waits a frame or two (as above). Without the
        // Importer: here, past kImportBudgetMs of imports in a frame the others wait. An import never makes a frame late.
        if (buffer->kind == BufferHandoff::Kind::Dmabuf) {
            const bool yuv = yuvDmabuf(*target, *buffer);
            const std::string key = importKey(*buffer, yuv ? lumaFormat(buffer->drmFormat) : target->source, yuv);
            if (!key.empty() && !importCache.contains(key)) {
                if (const auto failed = failedImports.find(key); failed != failedImports.end()) {
                    if (Clock::now() - failed->second < kImportRetry) {
                        ++notShown;
                        done.push_back(std::move(buffer));
                        continue;
                    }
                    failedImports.erase(failed);
                }
                if (importer || frameImportMs >= kImportBudgetMs) {
                    if (importer) {
                        importer->request(*buffer);
                    }
                    ++deferred;
                    bridge.putBack(id, std::move(buffer));
                    continue;
                }
            }
        }
        SurfaceLayer &layer = layers[id];
        const bool fresh = layer.swapchain == XR_NULL_HANDLE;
        // The picture: the buffer's part the surface shows (all of it, or wp_viewport's source).
        const int pictureWidth = buffer->shownWidth();
        const int pictureHeight = buffer->shownHeight();
        layer.level = levelNext(layer, pictureWidth, pictureHeight); // its swapchain's size follows it
        const bool setUp = !swapchainFits(layer, target->swapchain, pictureWidth, pictureHeight) || layer.passImage == VK_NULL_HANDLE;
        if (setUp && (swapchainCount - swapchainsBefore >= kNewSwapchainsAFrame || frameLayerSetups >= kLayerSetupsAFrame)
            && !changingWindowSurfaces.contains(id)) {
            ++deferred;
            bridge.putBack(id, std::move(buffer));
            continue;
        }
        frameLayerSetups += setUp;
        // RIFT_HOME_TEST_LAYER_CHURN=3 (desk checks): a video's layer on another swapchain every frame, as when an app
        // replaces its surface (its own handed back, another spare, or a new one, taken and shown this frame).
        static const bool churnSwapchain = qEnvironmentVariableIntValue("RIFT_HOME_TEST_LAYER_CHURN") == 3;
        if (churnSwapchain && (buffer->drmFormat == DRM_FORMAT_NV12 || buffer->drmFormat == DRM_FORMAT_P010) && layer.swapchain != XR_NULL_HANDLE) {
            spareSwapchain(layer);
            std::rotate(spareSwapchains.begin(), spareSwapchains.end() - 1, spareSwapchains.end()); // its own taken last
        }
        if (!ensureSwapchain(layer, *target, pictureWidth, pictureHeight, buffer->width, buffer->height, true)) {
            if (swapchainPending) {
                bridge.putBack(id, std::move(buffer)); // (shown once its swapchain is made; a newer picture replaces it)
            } else {
                done.push_back(std::move(buffer));
            }
            continue;
        }
        if (fresh) {
            qCInfo(lcXr).noquote() << "surface" << id << "layer:" << QStringLiteral("%1x%2").arg(pictureWidth).arg(pictureHeight)
                                   << buffer->plan.toString() << "| swapchain VkFormat" << int(target->swapchain)
                                   << "| pass" << (target->floatOutput ? "rgba16f" : "rgba8")
                                   << ((target->flags & kOpaque) ? "opaque" : "");
        }
        if (!recording) {
            vkResetCommandBuffer(cmd, 0);
            vkResetDescriptorPool(device, descriptorPool, 0);
            VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmd, &cbbi);
            recording = true;
        }
        uint32_t index = 0;
        XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        const Clock::time_point acquiring = Clock::now();
        if (!check(xrAcquireSwapchainImage(layer.swapchain, &acquireInfo, &index), "xrAcquireSwapchainImage")) {
            done.push_back(std::move(buffer));
            continue;
        }
        XrSwapchainImageWaitInfo imageWait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        imageWait.timeout = XR_INFINITE_DURATION;
        xrWaitSwapchainImage(layer.swapchain, &imageWait);
        imageWaitMs += msSince(acquiring);
        acquired.push_back(layer.swapchain);

        // The window's outline on its surfaces: rounded corners, the outermost pixel ring clear (not on popups, beams,
        // cursors; not in the view-locked exactness check).
        const auto geometry = geometries.find(id);
        const bool art = geometry == geometries.end() && ownArtLayer(id);
        const bool outline = (geometry != geometries.end() || art) && !options.viewLocked;
        const float radius = geometry != geometries.end() && outline ? options.cornerRadius : 0.0f; // art: its own shape
        if (layer.hasImage && layer.hdr.transfer != buffer->plan.hdr.transfer) {
            // What the runtime is told changes (a video's first frames untagged, then PQ): its HDR layer, and the Rift
            // panel's "HDR content", follow the transfer sent here.
            qCInfo(lcXr).noquote() << "surface" << id << "now" << buffer->plan.toString();
        }
        layer.hdr = buffer->plan.hdr; // the resample pass decodes by it
        layer.drmFormat = buffer->drmFormat;
        copiedNow.insert(id);
        const Clock::time_point recordStart = Clock::now();
        const bool recorded = recordCopy(layer, *buffer, layer.images[index], *target,
                                         geometry != geometries.end() ? geometry->second
                                         : art ? SurfaceGeometry{0, 0, pictureWidth, pictureHeight, pictureWidth, pictureHeight}
                                               : SurfaceGeometry{},
                                         outline, radius, imports);
        if (recorded && !video3dWindows.empty()) {
            recordVideo3d(id, layer, &*buffer, acquired);
        }
        recordMs += msSince(recordStart);
        if (recorded) {
            layer.hasImage = true;
            layer.alpha = outline || !(target->flags & kOpaque);
            ++copies;
            if (buffer->shmSerial != 0) {
                bridge.markShmConsumed(id, buffer->shmSerial); // its kept image is this picture now
                const double sent = double(buffer->pixels.size()) / 1e6;
                const QRect &part = buffer->shmDamage;
                ++shmPictures;
                shmParts += !part.isEmpty();
                shmSentMegabytes += sent;
                shmWholeMegabytes += part.isEmpty() ? sent : sent * buffer->width * buffer->height / (double(part.width()) * part.height());
            }
        } else {
            ++notShown;
        }
        done.push_back(std::move(buffer));
    }
    // Windows that came nearer or went farther without a new buffer: their filtered copy made again from the full-size
    // picture, a few a frame.
    int rescalesNow = 0;
    for (auto &[id, layer] : layers) {
        if (rescalesNow >= 4 || !layer.hasImage || copiedNow.contains(id) || outOfView.contains(id) || layer.passImage == VK_NULL_HANDLE) {
            continue;
        }
        const int next = levelNext(layer, layer.width, layer.height);
        if (next == layer.level) {
            continue;
        }
        // Into or out of the enlarged copy: a swapchain of the other size (the full-size picture stays).
        const int previous = layer.level;
        static const bool logLevels = qEnvironmentVariableIsSet("RIFT_HOME_LOG_SWAPCHAINS");
        if (logLevels) {
            qCInfo(lcXr).noquote() << "refilter: layer" << id << layer.width << "x" << layer.height << "level" << previous << "->" << next << "want" << layer.wantLevel;
        }
        layer.level = next;
        const Target same{VK_FORMAT_UNDEFINED, layer.format, layer.storage, layer.storage == VK_FORMAT_R16G16B16A16_SFLOAT, 0, {}};
        if (!ensureSwapchain(layer, same, layer.width, layer.height, layer.passWidth, layer.passHeight)) {
            layer.level = previous;
            continue;
        }
        if (!recording) {
            vkResetCommandBuffer(cmd, 0);
            vkResetDescriptorPool(device, descriptorPool, 0);
            VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(cmd, &cbbi);
            recording = true;
        }
        uint32_t index = 0;
        XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        const Clock::time_point acquiring = Clock::now();
        if (!check(xrAcquireSwapchainImage(layer.swapchain, &acquireInfo, &index), "xrAcquireSwapchainImage")) {
            continue;
        }
        XrSwapchainImageWaitInfo imageWait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        imageWait.timeout = XR_INFINITE_DURATION;
        xrWaitSwapchainImage(layer.swapchain, &imageWait);
        imageWaitMs += msSince(acquiring);
        acquired.push_back(layer.swapchain);
        const Clock::time_point recordStart = Clock::now();
        if (recordShow(layer, layer.images[index]) && !video3dWindows.empty()) {
            recordVideo3d(id, layer, nullptr, acquired);
        }
        recordMs += msSince(recordStart);
        ++rescalesNow;
        ++rescaled;
    }
    // A live picture in front of the eyes, made again every frame with this frame's turn (a new picture was made with it
    // as it was copied).
    if (liveFront && !copiedNow.contains(kLiveRoomLayer)) {
        const auto live = layers.find(kLiveRoomLayer);
        if (live != layers.end() && live->second.hasImage && live->second.passImage != VK_NULL_HANDLE && live->second.swapchain != XR_NULL_HANDLE
            && live->second.lens) {
            if (!recording) {
                vkResetCommandBuffer(cmd, 0);
                vkResetDescriptorPool(device, descriptorPool, 0);
                VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                vkBeginCommandBuffer(cmd, &cbbi);
                recording = true;
            }
            uint32_t index = 0;
            XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            const Clock::time_point acquiring = Clock::now();
            if (check(xrAcquireSwapchainImage(live->second.swapchain, &acquireInfo, &index), "xrAcquireSwapchainImage")) {
                XrSwapchainImageWaitInfo imageWait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                imageWait.timeout = XR_INFINITE_DURATION;
                xrWaitSwapchainImage(live->second.swapchain, &imageWait);
                imageWaitMs += msSince(acquiring);
                acquired.push_back(live->second.swapchain);
                const Clock::time_point recordStart = Clock::now();
                recordShow(live->second, live->second.images[index]);
                recordMs += msSince(recordStart);
            }
        }
    }
    const Clock::time_point copySubmit = Clock::now();
    if (recording) {
        vkEndCommandBuffer(cmd);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        vkQueueSubmit(queue, 1, &submit, fence);
        // Copies are small; waiting here lets the clients have their buffers back at once.
        vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000ull);
        vkResetFences(device, 1, &fence);
        if (!video3dWindows.empty()) {
            // Did a model run on the card while the copies waited for it (another context's work shares its time)?
            const Clock::time_point waited = Clock::now();
            const auto ns = [](Clock::time_point t) {
                return int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count());
            };
            bool flat = false;
            bool overlapped = false;
            for (const auto &[id, w] : video3dWindows) {
                if (w.worker && w.kind == Video3d::PictureKind::Flat) {
                    flat = true;
                    const auto [start, end] = w.worker->modelRun();
                    overlapped = overlapped || (start != 0 && start < ns(waited) && (end < start || end > ns(copySubmit)));
                }
            }
            if (flat) {
                (overlapped ? waitWithModel : waitWithoutModel).add(std::chrono::duration<double, std::milli>(waited - copySubmit).count());
            }
            readVideo3dProbes();
        }
    }
    copyWaitTime.add(msSince(copySubmit));
    const Clock::time_point finishStart = Clock::now();
    for (VkImageView v : frameViews) {
        vkDestroyImageView(device, v, nullptr);
    }
    frameViews.clear();
    for (XrSwapchain swapchain : acquired) {
        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(swapchain, &releaseInfo);
    }
    // Windows' 3D: both eyes' pictures from the picture the newest depth is of (its own depth: a few ms after it came,
    // by the next frame), not shown yet: every picture shown with its own depth, a frame after it came, the video's own
    // pace. A picture whose depth is late waits for it, three frames at most, then goes with the newest depth (the model
    // fell behind: better a picture than none). After the copies, on their own command buffer, not waited for: the
    // frame goes on while the card makes them (they read only kept pictures; waitEyeWork() before the next frame).
    bool eyesRecording = false;
    std::vector<XrSwapchain> eyeAcquired;
    for (auto &[windowId, w] : video3dWindows) {
        if (w.kind != Video3d::PictureKind::Flat || !w.hasShift) {
            continue;
        }
        KeptPicture *next = nullptr;
        KeptPicture *newest = nullptr;
        for (KeptPicture &k : w.kept) {
            if (k.id == 0 || k.shown || k.frame >= video3dFrame || k.image == VK_NULL_HANDLE) {
                continue;
            }
            if (k.probeId != 0 && k.probeId == w.shiftId) {
                next = &k;
            }
            if (!newest || k.id > newest->id) {
                newest = &k;
            }
        }
        if (!next && newest && newest->frame + 3 <= video3dFrame) {
            next = newest;
        }
        if (!next) {
            continue;
        }
        if (next->probeId != 0 && next->probeId == w.shiftId) {
            ++w.ownDepthNow;
        }
        for (KeptPicture &k : w.kept) {
            if (k.id != 0 && k.id <= next->id) {
                if (video3dRecorder && k.id < next->id && !k.shown) {
                    video3dRecorder->event("skip", w.stream(), k.id, {{"frame", double(video3dFrame)}, {"for", double(next->id)}});
                }
                k.shown = true; // (older ones not shown now: they would go backwards)
            }
        }
        if (const auto layer = layers.find(w.surface); layer != layers.end()) {
            if (!eyesRecording) {
                vkResetCommandBuffer(eyeCmd, 0);
                vkResetDescriptorPool(device, eyeDescriptorPool, 0);
                VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                vkBeginCommandBuffer(eyeCmd, &cbbi);
                if (eyeQueries != VK_NULL_HANDLE) {
                    vkCmdResetQueryPool(eyeCmd, eyeQueries, 0, 2);
                    vkCmdWriteTimestamp(eyeCmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, eyeQueries, 0);
                }
                eyesRecording = true;
            }
            std::swap(cmd, eyeCmd); // (recordEyes and the barriers record into cmd)
            const bool made = recordEyes(w, layer->second, *next, eyeAcquired);
            std::swap(cmd, eyeCmd);
            if (video3dRecorder) {
                video3dRecorder->event("eyes", w.stream(), next->id,
                                       {{"frame", double(video3dFrame)}, {"depth", double(w.shiftId)}, {"own", next->probeId != 0 && next->probeId == w.shiftId ? 1 : 0},
                                        {"ok", made ? 1 : 0}, {"ageFrames", double(video3dFrame - next->frame)}});
            }
            if (made) {
                w.eyesColour = next->id;
                w.eyesDepth = w.shiftId;
            }
        }
    }
    if (eyesRecording) {
        if (eyeQueries != VK_NULL_HANDLE) {
            vkCmdWriteTimestamp(eyeCmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, eyeQueries, 1);
            eyeTimed = true;
        }
        vkEndCommandBuffer(eyeCmd);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &eyeCmd;
        vkQueueSubmit(queue, 1, &submit, eyeFence);
        eyeWorkPending = true;
        eyeViews.insert(eyeViews.end(), frameViews.begin(), frameViews.end());
        frameViews.clear();
        for (XrSwapchain swapchain : eyeAcquired) {
            XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            xrReleaseSwapchainImage(swapchain, &releaseInfo);
        }
    }
    for (auto &[image, memory] : imports) {
        vkDestroyImage(device, image, nullptr);
        vkFreeMemory(device, memory, nullptr);
    }
    for (auto &buffer : done) {
        bridge.release(std::move(buffer));
    }
    finishTime.add(msSince(finishStart));
    imageWaitTime.add(imageWaitMs);
    importTime.add(frameImportMs);
    recordTime.add(recordMs);
    imageMakeTime.add(frameImageMs);
    frameImageMs = 0.0;
    copyTime.add(msSince(frameStart));

    // Where the head is, the windows in the room, and what the controllers do with them.
    const XrTime displayTime = frameState.predictedDisplayTime;
    const float dt = lastDisplayTime ? std::clamp(float(displayTime - lastDisplayTime) * 1e-9f, 0.0f, 0.1f) : 0.011f;
    lastDisplayTime = displayTime;
    XrSpaceLocation headLocation{XR_TYPE_SPACE_LOCATION};
    const bool headValid = XR_SUCCEEDED(xrLocateSpace(viewSpace, space, displayTime, &headLocation))
        && (headLocation.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
    if (headValid) {
        roomHead = toPose(headLocation.pose);
    }
    if (reclineProgress < 1.0f) {
        reclineProgress = std::min(1.0f, reclineProgress + dt / Spatial::kReclineSeconds);
        recline = Spatial::reclineBlend(reclineFrom, reclineTarget, Spatial::reclineEase(reclineProgress), layout.home().position);
    }
    head = recline.inverse() * roomHead;
    if (options.deskView) {
        head = Spatial::Pose{}; // the room laid out around the headset's own view (its quads are in VIEW space)
    }
    if (headValid && liveRoom) {
        // Located for the predicted display time: at that moment, as the runtime gives it on the monotonic clock; else
        // about two frames from now.
        const std::optional<Clock::time_point> shown = steadyTime(displayTime);
        const Clock::time_point headAt = shown.value_or(Clock::now() + std::chrono::milliseconds(22));
        liveHeads.add(headAt, roomHead);
        liveRoom->headMoved(headAt, {roomHead.orientation.x, roomHead.orientation.y, roomHead.orientation.z, roomHead.orientation.w},
                            {roomHead.position.x, roomHead.position.y, roomHead.position.z});
        if (liveHeadsRecord) {
            const Spatial::Quat &q = roomHead.orientation;
            const Spatial::Vec3 &v = roomHead.position;
            liveHeadsRecord->write(QStringLiteral("%1,%2,%3,%4,%5,%6,%7,%8,%9\n")
                                       .arg(qint64(std::chrono::duration_cast<std::chrono::nanoseconds>(headAt.time_since_epoch()).count()))
                                       .arg(qint64(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count()))
                                       .arg(double(q.x), 0, 'f', 6)
                                       .arg(double(q.y), 0, 'f', 6)
                                       .arg(double(q.z), 0, 'f', 6)
                                       .arg(double(q.w), 0, 'f', 6)
                                       .arg(double(v.x), 0, 'f', 4)
                                       .arg(double(v.y), 0, 'f', 4)
                                       .arg(double(v.z), 0, 'f', 4)
                                       .toUtf8());
        }
        if (!liveClockSaid) {
            liveClockSaid = true;
            qCInfo(lcXr).noquote() << (shown ? QStringLiteral("live room: head poses at the runtime's display time, %1 ms from now")
                                                   .arg(std::chrono::duration<double, std::milli>(*shown - Clock::now()).count(), 0, 'f', 1)
                                             : QStringLiteral("live room: head poses at about two frames from now (the runtime gives no clock conversion)"));
        }
    }
    updateLensTest(displayTime);
    if (sharpDensity <= 0.0f && !sharpOff && eyeWidth > 0 && headValid) {
        // Pixels a radian at the lens centre: the recommended width over the views' tangent width.
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
        locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locate.displayTime = displayTime;
        locate.space = viewSpace;
        XrViewState viewState{XR_TYPE_VIEW_STATE};
        XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t located = 0;
        if (XR_SUCCEEDED(xrLocateViews(session, &locate, &viewState, 2, &located, views)) && located > 0) {
            float tangents = 0.0f;
            for (uint32_t v = 0; v < located; ++v) {
                tangents += std::tan(views[v].fov.angleRight) - std::tan(views[v].fov.angleLeft);
            }
            tangents /= float(located);
            if (tangents > 0.1f) {
                const float native = float(eyeWidth) / tangents;
                sharpDensity = Spatial::Sharpness::targetDensity(native, options.pictureQuality, sharpFactor);
                qCInfo(lcXr).noquote() << QStringLiteral("sharp at a distance: the runtime's 1:1 density %1 px a radian (%2 px wide over %3), "
                                                         "picture quality %4 %; windows shown denser than %5 get an averaged copy at that density")
                                              .arg(native, 0, 'f', 0).arg(eyeWidth).arg(tangents, 0, 'f', 3).arg(options.pictureQuality)
                                              .arg(sharpDensity, 0, 'f', 0);
            }
        }
    }
    if (headValid) {
        headHistory.push_back(head);
        if (headHistory.size() > 45) {
            headHistory.erase(headHistory.begin());
        }
    }
    if (recentreFrames > 0) {
        --recentreFrames;
    } else if (recentreFrames == 0) {
        recentreFrames = -1;
        const std::optional<Spatial::Pose> oldToNew = Spatial::recentreFromHeads(headHistory);
        layout.recentered(oldToNew);
        headHistory.clear();
        if (reclined) {
            recline = reclineFrom = reclineTarget = Spatial::reclineTo(layout.home(), roomHead);
            reclineProgress = 1.0f;
            head = recline.inverse() * roomHead;
        }
        if (oldToNew) {
            qCInfo(lcXr).noquote() << QStringLiteral("recentered: the windows come to the new front, pinned ones stay (LOCAL moved %1 m, turned %2 degrees)")
                                          .arg(oldToNew->position.length(), 0, 'f', 2)
                                          .arg(2.0f * std::atan2(oldToNew->orientation.y, oldToNew->orientation.w) * 180.0f / float(M_PI), 0, 'f', 1);
        } else {
            qCInfo(lcXr) << "recentered: the windows come to the new front (LOCAL did not measurably move)";
        }
    }
    // Home and cinema fade in and out over a quarter second.
    const auto ease = [dt](float &value, float target) {
        const float step = dt / 0.25f;
        value = target > value ? std::min(target, value + step) : std::max(target, value - step);
    };
    ease(homeFade, launcherOpen ? 1.0f : 0.0f);
    ease(cinemaFade, layout.cinemaWindow() ? 1.0f : 0.0f);
    ease(liveViewFade, liveView ? 1.0f : 0.0f);
    if (!options.viewLocked) {
        std::vector<Spatial::WindowInfo> infos;
        for (const WindowPlacement &window : taken.windows) {
            infos.push_back({window.windowId, window.appId, window.width, window.height, window.fullscreen, window.pixelScale, window.x11,
                             window.maximized});
        }
        // The windows a session starts with line up side by side; later ones open in front of the user.
        if (focused && !firstFocusAt) {
            firstFocusAt = Clock::now();
        }
        layout.setOpenInFront(firstFocusAt && Clock::now() - *firstFocusAt > std::chrono::seconds(6));
        std::map<int, Spatial::Vec3> placedBefore;
        for (const auto &[id, window] : layout.windows()) {
            placedBefore[id] = window.pose.position;
        }
        layout.sync(infos, head);
        // Windows the layout moved by itself (back where they were once the window that pushed them aside went, out of
        // fullscreen): logged, as the moves aside are (makeMain()).
        for (const auto &[id, window] : layout.windows()) {
            const auto was = placedBefore.find(id);
            if (was != placedBefore.end() && (window.pose.position - was->second).length() > 0.01f) {
                const Spatial::Vec3 relative = window.pose.position - head.position;
                qCInfo(lcXr).noquote() << QStringLiteral("window %1 moved by the layout to %2 degrees, %3 m (out of a window's way that opened at "
                                                         "its own place behind it, back where it was, or out of fullscreen)")
                                              .arg(id)
                                              .arg(Spatial::azimuthOf(relative) * 180.0f / float(M_PI), 0, 'f', 1)
                                              .arg(std::hypot(relative.x, relative.z), 0, 'f', 2);
            }
        }
        // Settings' window in front whenever a new one appears: started from the dock, or the session's password
        // agent showing a prompt (a hidden Qt window comes back as a new one).
        if (const int window = settingsWindow(); window && (settingsToFront || window != settingsSeen)) {
            makeMain(window, "Settings in front");
            settingsToFront = false;
            settingsSeen = window;
        } else if (!window) {
            settingsSeen = 0;
        }
        // The keyboard by itself when the user taps a text field (if the setting says so): a text field focused in
        // the window last clicked (apps focus their fields when they start: Konsole's terminal is one); gone when left.
        bool wants = false;
        for (const WindowPlacement &window : taken.windows) {
            wants |= window.wantsKeyboard && window.windowId == lastClickedWindow;
        }
        if (options.keyboardShowOnTextField) {
            if (wants) {
                textFieldLeftAt.reset();
                if (!keyboardWanted && !keyboardOpen) {
                    openKeyboard(true, Spatial::azimuthOf(head.forward()));
                }
            } else if (keyboardWanted) {
                textFieldLeftAt = Clock::now();
            }
            if (!wants && textFieldLeftAt && Clock::now() - *textFieldLeftAt > std::chrono::milliseconds(1200)) {
                textFieldLeftAt.reset();
                if (keyboardOpen && keyboardAuto) {
                    closeKeyboard(bridge);
                }
            }
        }
        keyboardWanted = wants;
        layoutChrome();
        takeNotifications(bridge);
        interact(bridge, displayTime, dt);
        layout.updateFollow(head, dt);
        // The room as it is drawn below (a picture at environmentDistance, its light on): windows stay inside it, or
        // the eyes see them behind the room they are drawn over (SpatialLayout::setRoomBound).
        const auto room = layers.find(kEnvironmentLayer);
        const float roomLight = options.roomBrightness * (1.0f - (1.0f - options.cinemaRoomLight) * cinemaFade);
        const bool roomDrawn = room != layers.end() && room->second.hasImage && roomLight > 0.004f;
        if (roomScene && sceneLayer) {
            // A 3D room: in front of its nearest solid thing, above its floor or water (else drawn over the ground the
            // eyes see in front of them).
            layout.setRoomBound(layout.home().position, roomDrawn && std::isfinite(roomScene->nearest) ? roomScene->nearest : 0.0f);
            layout.setRoomFloor(roomDrawn ? std::optional<float>(layout.home().position.y + roomScene->floorY - roomSceneDrop()) : std::nullopt);
        } else {
            layout.setRoomBound(layout.home().position, roomDrawn && options.environmentDistance > 0.0f ? options.environmentDistance : 0.0f);
            layout.setRoomFloor(std::nullopt);
        }
        layout.keepWindowsInRoom();
        updateChromeArt();
        saveLayout(false);
    }

    // Layers: every surface of every window, on the window's plane, bottom to top; then beams and cursors.
    // Every layer that can be added (the vectors below must not grow: headers and next pointers point into them):
    // surfaces, frames, keyboard (with its bar and two highlights), home (and its plate), the dock (and two highlights),
    // two beams and two cursors.
    size_t count = 32 + chrome.size() * kChromeParts;
    for (const WindowPlacement &window : taken.windows) {
        count += window.surfaces.size();
    }
    shotLayers.clear();
    std::vector<XrCompositionLayerQuad> quads;
    std::vector<XrCompositionLayerCylinderKHR> cylinders; //!< curved windows' surfaces and bars
    std::vector<XrCompositionLayerHdrMNDX> hdrs;
    std::vector<const XrCompositionLayerBaseHeader *> headers;
    quads.reserve(count); // stable addresses: the headers and next pointers point into these
    cylinders.reserve(count);
    hdrs.reserve(count);
    float quadFade = 1.0f; //!< the layers added now are this visible (colour scale; hidden without the extension below 0.5)
    std::vector<XrCompositionLayerColorScaleBiasKHR> scales;
    scales.reserve(count + 2);
    std::vector<XrCompositionLayerBackdropBlurMNDX> blurs; //!< frosted glass behind the glass layers
    blurs.reserve(count);
    const auto canAdd = [&]() {
        return headers.size() < maxLayers && quadFade >= 0.01f && (colorScaleLayers || quadFade >= 0.5f);
    };
    // The structures chained on a layer: its HDR description, its fade, and on glass (the dock, the keyboard, the frame's
    // menu, Settings' window) the runtime's backdrop blur (RiftLinux: at most 4 blurred layers a view).
    XrCompositionLayerBackdropBlurMNDX chainedBlur{XR_TYPE_COMPOSITION_LAYER_BACKDROP_BLUR_MNDX}; //!< the blur chain() put on the layer it chained last (for the screenshot; none: radians 0)
    const auto chain = [&](const SurfaceLayer &layer, bool glass) -> const void * {
        chainedBlur = {XR_TYPE_COMPOSITION_LAYER_BACKDROP_BLUR_MNDX};
        const void *next = nullptr;
        const void **tail = &next;
        if (hdrExtension) {
            XrCompositionLayerHdrMNDX hdr{XR_TYPE_COMPOSITION_LAYER_HDR_MNDX};
            hdr.transfer = XrHdrTransferMNDX(layer.hdr.transfer);
            hdr.primaries = XrHdrPrimariesMNDX(layer.hdr.primaries);
            hdr.referenceWhiteNits = layer.hdr.referenceWhiteNits;
            hdr.masteringMinNits = layer.hdr.masteringMinNits;
            hdr.masteringMaxNits = layer.hdr.masteringMaxNits;
            hdr.maxContentLightLevelNits = layer.hdr.maxCllNits;
            hdr.maxFrameAverageLightLevelNits = layer.hdr.maxFallNits;
            hdr.sceneMaxNits = layer.hdr.sceneMaxNits; // the film's own scene light (an mpv's HDR10+, Dolby Vision), else 0: measured
            hdr.sceneAverageNits = layer.hdr.sceneAverageNits;
            hdrs.push_back(hdr);
            *tail = &hdrs.back();
            tail = &hdrs.back().next;
        }
        if (colorScaleLayers && quadFade < 0.999f) {
            // Premultiplied alpha: colour and alpha scaled together fade the layer out.
            XrCompositionLayerColorScaleBiasKHR fade{XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
            fade.colorScale = {quadFade, quadFade, quadFade, quadFade};
            fade.colorBias = {0.0f, 0.0f, 0.0f, 0.0f};
            scales.push_back(fade);
            *tail = &scales.back();
            tail = &scales.back().next;
        }
        // At most 4 blurred layers a view (RiftLinux); more glass stays clear glass (bottom to top: the windows'
        // first, the dock and cards last).
        if (glass && blurLayers && layer.alpha && quadFade > 0.95f && blurs.size() < kMaxBlurredLayers) {
            // Frosted: about a degree of blur, the colours a little livelier, a breath of the style's tint; full blur from
            // half the glass's alpha, none where it is clear (rounded corners stay sharp).
            const bool light = options.frameTheme == FrameArt::Theme::Light;
            XrCompositionLayerBackdropBlurMNDX blur{XR_TYPE_COMPOSITION_LAYER_BACKDROP_BLUR_MNDX};
            blur.blurRadians = 0.018f;
            blur.saturation = 1.25f;
            blur.tint = light ? XrColor4f{0.92f, 0.92f, 0.94f, 0.16f} : XrColor4f{0.02f, 0.02f, 0.025f, 0.30f};
            blur.maskAlpha = 0.4f;
            blurs.push_back(blur);
            chainedBlur = blur;
            *tail = &blurs.back();
            tail = &blurs.back().next;
        }
        return next;
    };
    // Sharp at a distance, for every layer shown (windows, Home, frames, cards, the keyboard): the level of
    // filtered copy it wants where it is nearest the eyes, from its pixels a metre; the least of the places it shows.
    std::unordered_map<const SurfaceLayer *, float> wanted;
    const auto want = [&](const SurfaceLayer &layer, const Spatial::Pose &pose, XrExtent2Df size) {
        if (options.viewLocked || sharpOff || sharpDensity <= 0.0f || size.width <= 0.0f || size.height <= 0.0f) {
            return;
        }
        const Spatial::Vec3 eye = pose.inverse().transform(head.position);
        const Spatial::Vec3 nearest{std::clamp(eye.x, -size.width / 2.0f, size.width / 2.0f), std::clamp(eye.y, -size.height / 2.0f, size.height / 2.0f), 0.0f};
        const float density = std::max(float(layer.width) / size.width, float(layer.height) / size.height);
        const float level = Spatial::Sharpness::wantedLevel(density, (eye - nearest).length(), sharpDensity);
        const auto [it, inserted] = wanted.try_emplace(&layer, level);
        if (!inserted) {
            it->second = std::min(it->second, level);
        }
    };
    // What the screenshot needs of a layer just added (the colour scale as chain() put it on).
    const auto record = [&](const SurfaceLayer &layer, Xr::ViewShot::Kind kind, const XrPosef &pose, XrSpace layerSpace) -> ShotLayer & {
        ShotLayer &shot = shotLayers.emplace_back();
        shot.layer = &layer;
        shot.kind = kind;
        shot.pose = toPose(pose);
        shot.headLocked = layerSpace != space;
        if (colorScaleLayers && quadFade < 0.999f) {
            std::fill(std::begin(shot.scale), std::end(shot.scale), quadFade);
        }
        return shot;
    };
    // The window being drawn's 3D (its surfaces each eye's own: Spatial::Stereo); off for everything else.
    Spatial::Stereo stereoNow = Spatial::Stereo::Off;
    // The window being drawn shows larger while its 3D film fills it (SpatialWindow::stretchX): each eye's picture fills it.
    bool stretchedNow = false;
    // Its 2D video made 3D: that surface's layer, and the window whose eyes' swapchains show it; none for everything else.
    const SurfaceLayer *convertedNow = nullptr;
    const Video3dWindow *convertedEyes = nullptr;
    // A recording's data window (RIFT_HOME_VIDEO3D_RECORD_DATA): the 3D window being drawn, whose layers are recorded as
    // they go out (none: not recorded), and the surface being added.
    const Video3dWindow *layersRecordedFor = nullptr;
    uint64_t surfaceNow = 0;
    // One layer as it goes out: its eye (0 left, 1 right, 2 both), its place in the frame's layers, its kind (0 quad: a
    // and b its width and height; 1 cylinder: radius, central angle, c its aspect ratio), where, and the part shown.
    const auto recordLayer = [&](const SurfaceLayer &layer, int eye, int kind, const XrPosef &pose, float a, float b, float c, const XrRect2Di &rect,
                                 bool headLocked) {
        const bool converted = convertedNow == &layer && convertedEyes;
        video3dRecorder->event("layer", layersRecordedFor->stream(), converted ? convertedEyes->eyesColour : 0,
                               {{"frame", double(video3dFrame)}, {"surface", double(surfaceNow)}, {"eye", eye}, {"order", double(headers.size() - 1)},
                                {"kind", kind}, {"x", pose.position.x}, {"y", pose.position.y}, {"z", pose.position.z}, {"qx", pose.orientation.x},
                                {"qy", pose.orientation.y}, {"qz", pose.orientation.z}, {"qw", pose.orientation.w}, {"a", a}, {"b", b}, {"c", c},
                                {"rectX", rect.offset.x}, {"rectY", rect.offset.y}, {"rectWidth", rect.extent.width}, {"rectHeight", rect.extent.height},
                                {"alpha", layer.alpha ? 1 : 0}, {"converted", converted ? 1 : 0}, {"headLocked", headLocked ? 1 : 0},
                                {"float", layer.storage == VK_FORMAT_R16G16B16A16_SFLOAT ? 1 : 0}, {"transfer", double(int(layer.hdr.transfer))},
                                {"level", layer.level}, {"width", layer.width}, {"height", layer.height},
                                {"displayNs", double(frameState.predictedDisplayTime)}});
    };
    // Each eye's part of a layer's picture and how much of its place it fills (its own picture, both eyes, when off).
    const auto eyeParts = [&stereoNow, &stretchedNow, &convertedNow, &convertedEyes](const SurfaceLayer &layer) {
        const XrRect2Di shown = shownRect(layer);
        if (convertedNow == &layer && convertedEyes) { // each eye its own swapchain, the same part of it
            const XrRect2Di eyes = convertedEyes->eyesRect;
            const std::array<std::pair<XrRect2Di, XrEyeVisibility>, 2> parts{{{eyes, XR_EYE_VISIBILITY_LEFT}, {eyes, XR_EYE_VISIBILITY_RIGHT}}};
            return std::tuple{2, parts, 1.0f, 1.0f};
        }
        // A full picture each eye: at half its place (its own shape), or filling a window shown larger for it.
        const auto [sx, sy] = stretchedNow ? std::pair{1.0f, 1.0f} : Spatial::eyeScale(stereoNow, layer.width, layer.height);
        std::array<std::pair<XrRect2Di, XrEyeVisibility>, 2> parts{};
        for (int eye = 0; eye < 2; ++eye) {
            const Spatial::PixelRect r = Spatial::eyeRect(stereoNow, eye, {shown.offset.x, shown.offset.y, shown.extent.width, shown.extent.height});
            parts[size_t(eye)] = {{{r.x, r.y}, {r.width, r.height}}, eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT};
        }
        return std::tuple{stereoNow == Spatial::Stereo::Off ? 1 : 2, parts, sx, sy};
    };
    // The left eye's part of a picture (a screenshot's), as a share of it.
    const auto eyePart = [](Spatial::Stereo mode) {
        return mode == Spatial::Stereo::SideBySide ? std::array<float, 4>{0.0f, 0.0f, 0.5f, 1.0f}
            : mode == Spatial::Stereo::TopBottom   ? std::array<float, 4>{0.0f, 0.0f, 1.0f, 0.5f}
                                                   : std::array<float, 4>{0.0f, 0.0f, 1.0f, 1.0f};
    };
    const auto addQuad = [&](const SurfaceLayer &layer, const Spatial::Pose &pose, XrExtent2Df size, XrSpace quadSpace, bool glass = false) {
        auto [eyes, parts, sx, sy] = eyeParts(layer);
        for (int eye = 0; eye < eyes; ++eye) {
            if (!canAdd()) {
                return;
            }
            const XrExtent2Df eyeSize{size.width * sx, size.height * sy};
            want(layer, pose, eyeSize);
            XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
            quad.layerFlags = layer.alpha ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;
            quad.space = quadSpace;
            quad.eyeVisibility = eyes == 1 ? XR_EYE_VISIBILITY_BOTH : parts[size_t(eye)].second;
            quad.subImage.swapchain = convertedNow == &layer && convertedEyes ? convertedEyes->eyes[size_t(eye)].swapchain : layer.swapchain;
            if (convertedNow == &layer && convertedEyes && video3dRecorder) {
                video3dRecorder->event("submit", convertedEyes->stream(), convertedEyes->eyesColour,
                                       {{"eye", eye}, {"frame", double(video3dFrame)}, {"depth", double(convertedEyes->eyesDepth)},
                                        {"displayNs", double(frameState.predictedDisplayTime)}});
            }
            quad.subImage.imageRect = eyes == 1 ? shownRect(layer) : parts[size_t(eye)].first;
            quad.pose = toXr(quadSpace == space ? recline * pose : pose);
            quad.size = eyeSize;
            quad.next = chain(layer, glass);
            quads.push_back(quad);
            headers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&quads.back()));
            if (layersRecordedFor) {
                recordLayer(layer, eyes == 1 ? 2 : eye, 0, quad.pose, quad.size.width, quad.size.height, 0.0f, quad.subImage.imageRect, quadSpace != space);
            }
            if (eye > 0) {
                continue; // a screenshot shows what the left eye sees
            }
            ShotLayer &shot = record(layer, Xr::ViewShot::Kind::Quad, quad.pose, quadSpace);
            shot.rect = quad.subImage.imageRect;
            shot.part = eyePart(stereoNow);
            shot.width = eyeSize.width;
            shot.height = eyeSize.height;
            shot.blurRadians = chainedBlur.blurRadians;
            shot.blurSaturation = chainedBlur.saturation;
            std::copy_n(&chainedBlur.tint.r, 4, shot.blurTint);
            shot.blurMaskAlpha = chainedBlur.maskAlpha;
        }
    };
    /*!
     * A piece of a curved window: @p width x @p height metres of arc on the cylinder of @p radius
     * whose axis is @p surface's Y through (0, 0, radius), centred @p x, @p y along it (window-local metres), @p lift in
     * front. The cylinder layer shows its image around -Z from its pose, so the pose sits on the axis, turned to x.
     */
    const auto addArc = [&](const SurfaceLayer &layer, const Spatial::Pose &surface, float radius, float fullX, float fullY, float fullWidth,
                            float fullHeight, float lift, XrSpace arcSpace, bool glass = false) {
        auto [eyes, parts, sx, sy] = eyeParts(layer);
        // A full picture each eye (Spatial::eyeScale): the window's middle stays, each piece that much narrower or lower.
        const float x = fullX * sx, y = fullY * sy, width = fullWidth * sx, height = fullHeight * sy;
        for (int eye = 0; eye < eyes; ++eye) {
            if (!canAdd()) {
                return;
            }
            want(layer, {surface.orientation, surface.transform({x, y, 0.0f})}, {width, height}); // as if flat: near enough
            XrCompositionLayerCylinderKHR arc{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
            arc.layerFlags = layer.alpha ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0;
            arc.space = arcSpace;
            arc.eyeVisibility = eyes == 1 ? XR_EYE_VISIBILITY_BOTH : parts[size_t(eye)].second;
            arc.subImage.swapchain = convertedNow == &layer && convertedEyes ? convertedEyes->eyes[size_t(eye)].swapchain : layer.swapchain;
            if (convertedNow == &layer && convertedEyes && video3dRecorder) {
                video3dRecorder->event("submit", convertedEyes->stream(), convertedEyes->eyesColour,
                                       {{"eye", eye}, {"frame", double(video3dFrame)}, {"depth", double(convertedEyes->eyesDepth)},
                                        {"displayNs", double(frameState.predictedDisplayTime)}});
            }
            arc.subImage.imageRect = eyes == 1 ? shownRect(layer) : parts[size_t(eye)].first;
            const Spatial::Pose arcPose{surface.orientation * Spatial::Quat::fromYaw(-x / radius), surface.transform({0.0f, y, radius})};
            arc.pose = toXr(arcSpace == space ? recline * arcPose : arcPose);
            arc.radius = radius - lift;
            arc.centralAngle = width / radius;
            arc.aspectRatio = width / height; // the arc's height: radius x angle / aspect = height
            arc.next = chain(layer, glass);
            cylinders.push_back(arc);
            headers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&cylinders.back()));
            if (layersRecordedFor) {
                recordLayer(layer, eyes == 1 ? 2 : eye, 1, arc.pose, arc.radius, arc.centralAngle, arc.aspectRatio, arc.subImage.imageRect, arcSpace != space);
            }
            if (eye > 0) {
                continue; // a screenshot shows what the left eye sees
            }
            ShotLayer &shot = record(layer, Xr::ViewShot::Kind::Cylinder, arc.pose, arcSpace);
            shot.rect = arc.subImage.imageRect;
            shot.part = eyePart(stereoNow);
            shot.radius = arc.radius;
            shot.centralAngle = arc.centralAngle;
            shot.aspectRatio = arc.aspectRatio;
            shot.blurRadians = chainedBlur.blurRadians;
            shot.blurSaturation = chainedBlur.saturation;
            std::copy_n(&chainedBlur.tint.r, 4, shot.blurTint);
            shot.blurMaskAlpha = chainedBlur.maskAlpha;
        }
    };
    const std::map<int, float> angles = layoutAngles(taken.windows, options.pixelsPerMeter, options.distance, options.gapDegrees);
    const XrSpace base = options.deskView ? viewSpace : space; //!< the room's space

    // The room around, behind everything: a panorama on a sphere far away, or a photo on a curved screen in front of
    // the home, its middle a little below eye height (where a photo's horizon usually is). Not in the exactness check.
    XrCompositionLayerCylinderKHR cylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
    // A new room: its scene's layer (its pictures to the GPU: a moment, once).
    if (roomSceneChanged) {
        roomSceneChanged = false;
        destroySceneLayer();
        roomScene = std::move(pendingRoomScene);
        pendingRoomScene.reset();
        if (roomScene) {
            createSceneLayer();
            roomSceneStart = Clock::now();
        }
    }
    XrCompositionLayerProjection sceneProjection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView sceneViews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerEquirect2KHR equirect{XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR};
    XrCompositionLayerHdrMNDX environmentHdr{XR_TYPE_COMPOSITION_LAYER_HDR_MNDX};
    XrCompositionLayerColorScaleBiasKHR environmentDim{XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
    const auto environment = layers.find(kEnvironmentLayer);
    // The room's brightness (Settings), and in cinema its light down to the cinema setting's share of that: off, 15 %
    // (a theater; a quarter was not dim enough) or 40 %. Off: not drawn at all.
    // The live view: the room fades out under the camera's view of the real one (shown at full light).
    const float light = options.roomBrightness * (1.0f - (1.0f - options.cinemaRoomLight) * cinemaFade) * (1.0f - liveViewFade);
    const float liveLight = liveView ? 1.0f : light;
    if (!options.viewLocked && environment != layers.end() && environment->second.hasImage && light > 0.004f) {
        const SurfaceLayer &layer = environment->second;
        const Spatial::Pose &home = layout.home();
        environmentHdr.transfer = XrHdrTransferMNDX(layer.hdr.transfer);
        environmentHdr.primaries = XrHdrPrimariesMNDX(layer.hdr.primaries);
        environmentHdr.referenceWhiteNits = layer.hdr.referenceWhiteNits;
        // A room is one still picture: its peak is every frame's scene peak, so the runtime maps it the same wherever
        // one looks (measured from the view, the sky brightened over half a second each time the sun left it). With
        // the room's brightness (the colour scale below) the peak shown is that much lower.
        const float shownPeak = layer.hdr.maxCllNits * (colorScaleLayers ? light : 1.0f);
        environmentHdr.maxContentLightLevelNits = shownPeak;
        environmentHdr.sceneMaxNits = shownPeak;
        if (colorScaleLayers && light < 0.999f) {
            environmentDim = {XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR, nullptr, {light, light, light, 1.0f}, {0.0f, 0.0f, 0.0f, 0.0f}};
            environmentHdr.next = &environmentDim;
        }
        const XrSwapchainSubImage image{layer.swapchain, shownRect(layer), 0};
        const float aspect = float(layer.width) / float(layer.height);
        if (environmentPanorama && equirectLayers) {
            equirect.next = hdrExtension ? &environmentHdr : nullptr;
            equirect.space = base;
            equirect.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            equirect.subImage = image;
            equirect.pose = toXr({home.orientation * Spatial::Quat::fromYaw(-Spatial::radians(options.roomTurnDegrees)), home.position});
            // Room-sized, so both eyes place it (0: infinitely far): a 3D room's sky is far beyond its scene.
            equirect.radius = roomScene && sceneLayer ? 0.0f : options.environmentDistance;
            equirect.centralHorizontalAngle = 2.0f * float(M_PI);
            equirect.upperVerticalAngle = float(M_PI) / 2.0f;
            equirect.lowerVerticalAngle = -float(M_PI) / 2.0f;
            headers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&equirect));
            ShotLayer &shot = record(layer, Xr::ViewShot::Kind::Equirect, equirect.pose, base);
            shot.radius = equirect.radius;
            shot.centralAngle = equirect.centralHorizontalAngle;
            shot.upperAngle = equirect.upperVerticalAngle;
            shot.lowerAngle = equirect.lowerVerticalAngle;
            if (colorScaleLayers && light < 0.999f) {
                std::fill_n(shot.scale, 3, light);
            }
        } else if (cylinderLayers) {
            cylinder.next = hdrExtension ? &environmentHdr : nullptr;
            cylinder.space = base;
            cylinder.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            cylinder.subImage = image;
            cylinder.pose = toXr({home.orientation, home.position + Spatial::Vec3{0.0f, -0.15f, 0.0f}});
            cylinder.radius = options.environmentDistance;
            cylinder.centralAngle = Spatial::radians(options.environmentAngle);
            cylinder.aspectRatio = aspect;
            headers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&cylinder));
            ShotLayer &shot = record(layer, Xr::ViewShot::Kind::Cylinder, cylinder.pose, base);
            shot.radius = cylinder.radius;
            shot.centralAngle = cylinder.centralAngle;
            shot.aspectRatio = cylinder.aspectRatio;
            if (colorScaleLayers && light < 0.999f) {
                std::fill_n(shot.scale, 3, light);
            }
        } else {
            const float width = 2.0f * options.environmentDistance * std::tan(Spatial::radians(options.environmentAngle) / 2.0f);
            // The room stays where it is when reclined: addQuad's recline undone.
            addQuad(layer, recline.inverse() * Spatial::Pose{home.orientation, home.transform({0.0f, -0.15f, -options.environmentDistance})},
                    {width, width / aspect}, base);
        }
    }
    // A live room's picture (experimental), where the camera looked: in the room, under the windows.
    XrCompositionLayerColorScaleBiasKHR liveDim{XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
    const auto live = layers.find(kLiveRoomLayer);
    XrCompositionLayerEquirect2KHR surroundLayer{XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR};
    XrCompositionLayerColorScaleBiasKHR surroundDim{XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR};
    if (liveRoom && !options.viewLocked && liveLight > 0.004f) {
        // The picture as a large curved window around the user at its distance (as a cinema screen at the room's
        // boundary), as many degrees across as the camera sees; flat where the runtime has no curved layers.
        // Flat: a camera's picture is a rectilinear projection (its x the tangent of the angle), which a flat window shows
        // true, each pixel where the camera saw it. On a curve (x linear in the angle) the wide camera's (99 degrees
        // across) was up to 5.6 degrees off at a third of the way out, and everything slid through that as the head
        // turned: the picture swam (the first camera's 54 degrees: under 1).
        // The live view's: in the room where the head looked when it was taken (a camera on the headset).
        const bool front = liveOnHeadset && liveCaptureCamera && !options.deskView;
        const auto addLive = [&](const SurfaceLayer &layer, const Spatial::LiveQuad &quad, XrCompositionLayerColorScaleBiasKHR &dim) {
            const size_t quadsBefore = quads.size(), arcsBefore = cylinders.size();
            if (front) {
                // The camera's picture turned inside its level frame (the camera's roll on the headset taken out): its
                // edges would stand at that roll inside it, read as a tilt. Only its middle that fills the level frame is
                // shown (as a straightened photo is cropped), as large as it is: for the camera's roll on the headset and
                // the head's own lean up to 3 degrees.
                const Spatial::Quat &m = liveMount;
                const float roll = std::abs(std::atan2(2.0f * (m.w * m.z + m.x * m.y), 1.0f - 2.0f * (m.y * m.y + m.z * m.z))) + 3.0f * float(M_PI) / 180.0f;
                const float aspect = quad.width / std::max(quad.height, 1e-3f);
                const float crop = std::clamp(0.97f * std::min(1.0f / (std::cos(roll) + std::sin(roll) / aspect), 1.0f / (std::cos(roll) + aspect * std::sin(roll))),
                                              0.5f, 1.0f);
                if (layer.shownPose) {
                    // In the room where the head looked when its picture was taken (made for it): turned by the runtime
                    // for every frame shown.
                    addQuad(layer, recline.inverse() * *layer.shownPose, {quad.width * crop, quad.height * crop}, base);
                } else {
                    addQuad(layer, Spatial::Pose{liveViewFacing, liveViewFacing.rotate({0.0f, 0.0f, -liveDistance})}, {quad.width * crop, quad.height * crop},
                            viewSpace);
                }
                if (crop < 1.0f && quads.size() > quadsBefore) {
                    XrRect2Di &rect = quads.back().subImage.imageRect;
                    const int w = int(float(rect.extent.width) * crop), h = int(float(rect.extent.height) * crop);
                    rect.offset.x += (rect.extent.width - w) / 2;
                    rect.offset.y += (rect.extent.height - h) / 2;
                    rect.extent = {w, h};
                    if (!shotLayers.empty() && shotLayers.back().layer == &layer) {
                        shotLayers.back().rect = rect;
                    }
                }
            } else {
                addQuad(layer, recline.inverse() * quad.pose, {quad.width, quad.height}, base);
            }
            const void **next = quads.size() > quadsBefore ? &quads.back().next : cylinders.size() > arcsBefore ? &cylinders.back().next : nullptr;
            if (next && colorScaleLayers && liveLight < 0.999f) {
                dim = {XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR, *next, {liveLight, liveLight, liveLight, 1.0f}, {0.0f, 0.0f, 0.0f, 0.0f}};
                *next = &dim;
            }
        };
        // The surround first (on a sphere at the picture's distance, its middle where that picture looked), the sharp
        // picture over it.
        const auto surround = layers.find(kLiveSurroundLayer);
        // Unless set off (it turns with the head: what the camera saw last, where it looked).
        const bool glow = liveGlow;
        if (glow && equirectLayers && liveSurroundPose && surround != layers.end() && surround->second.hasImage && canAdd()) {
            // In front of the eyes it turns with them, its middle on the camera's axis (around the picture there).
            // The live view's: in the room with its picture (its middle where that picture looked, level).
            const auto picture = layers.find(kLiveRoomLayer);
            const std::optional<Spatial::Pose> withPicture = liveView && picture != layers.end() && picture->second.shownPose
                ? std::optional(Spatial::Pose{picture->second.shownPose->orientation,
                                              picture->second.shownPose->position - picture->second.shownPose->orientation.rotate({0.0f, 0.0f, -liveDistance})})
                : std::nullopt;
            surroundLayer.space = front && !withPicture ? viewSpace : base;
            surroundLayer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            surroundLayer.subImage = {surround->second.swapchain, shownRect(surround->second), 0};
            surroundLayer.pose = toXr(withPicture ? *withPicture : front ? Spatial::Pose{liveMount, {}} : *liveSurroundPose);
            surroundLayer.radius = liveDistance;
            surroundLayer.centralHorizontalAngle = 2.0f * float(M_PI);
            surroundLayer.upperVerticalAngle = float(M_PI) / 2.0f;
            surroundLayer.lowerVerticalAngle = -float(M_PI) / 2.0f;
            if (colorScaleLayers && liveLight < 0.999f) {
                surroundDim = {XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR, nullptr, {liveLight, liveLight, liveLight, 1.0f}, {0.0f, 0.0f, 0.0f, 0.0f}};
                surroundLayer.next = &surroundDim;
            }
            headers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&surroundLayer));
            ShotLayer &shot = record(surround->second, Xr::ViewShot::Kind::Equirect, surroundLayer.pose, base);
            shot.radius = surroundLayer.radius;
            shot.centralAngle = surroundLayer.centralHorizontalAngle;
            shot.upperAngle = surroundLayer.upperVerticalAngle;
            shot.lowerAngle = surroundLayer.lowerVerticalAngle;
        }
        if (liveQuad && !livePictureStale && live != layers.end() && live->second.hasImage) {
            addLive(live->second, *liveQuad, liveDim);
        }
        if (liveQuad && !livePictureStale && live != layers.end() && live->second.hasImage) {
            // Always its twice-as-big copy (Lanczos-2, sharpened as the source asks): a camera's picture shown larger
            // than its pixels (the fast one) or about as large (the best one, supersampled), crisper either way.
            // Through its lens (the camera's calibration): always the enlarged copy, made a pinhole's as it is made.
            live->second.sharpen = liveSharpen;
            live->second.lens = liveLensRemap;
            live->second.rowsTurn = liveRowsTurn;
            // A lens' picture finer than the display at its middle (18 pixels a degree and more: a camera's processor's
            // twice-as-big one, 21): made a pinhole's at its own size, else in the enlarged copy.
            const bool fine = liveLensRemap && liveLensRemap->focal * float(M_PI) / 180.0f >= 18.0f;
            if (fine && !options.viewLocked) {
                wanted[&live->second] = 0.0f;
            } else if (((!sharpOff && liveSharpen > 0.0f) || liveLensRemap) && !options.viewLocked) {
                wanted[&live->second] = float(Spatial::Sharpness::kUpLevel);
            }
        }
    }
    // A 3D room's scene, over its sky and under the windows, drawn for both eyes where they will be.
    if (sceneLayer && sceneLayer->renderer.ready() && roomScene && frameState.shouldRender && !options.viewLocked && light > 0.004f
        && environment != layers.end() && environment->second.hasImage) {
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
        locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locate.displayTime = frameState.predictedDisplayTime;
        locate.space = space; // the room's (LOCAL): a projection layer in VIEW space is not shown
        XrViewState viewState{XR_TYPE_VIEW_STATE};
        XrView eyes[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t located = 0;
        const XrViewStateFlags needed = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        // Where the room is: its sky's place (the home, turned by Settings); in a desk view laid out around the
        // headset's view, as the sky is.
        const Spatial::Pose &home = layout.home();
        Spatial::Pose roomPose{home.orientation * Spatial::Quat::fromYaw(-Spatial::radians(options.roomTurnDegrees)),
                               home.position - Spatial::Vec3{0.0f, roomSceneDrop(), 0.0f}};
        bool placed = true;
        if (options.deskView) {
            XrSpaceLocation viewLocation{XR_TYPE_SPACE_LOCATION};
            placed = XR_SUCCEEDED(xrLocateSpace(viewSpace, space, frameState.predictedDisplayTime, &viewLocation))
                && (viewLocation.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0;
            roomPose = toPose(viewLocation.pose) * roomPose;
        }
        if (placed && XR_SUCCEEDED(xrLocateViews(session, &locate, &viewState, 2, &located, eyes)) && located == 2
            && (viewState.viewStateFlags & needed) == needed) {
            SceneLayer &sl = *sceneLayer;
            uint32_t indices[2] = {0, 0};
            bool acquiredBoth = true;
            for (int eye = 0; eye < 2 && acquiredBoth; ++eye) {
                XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                acquiredBoth = XR_SUCCEEDED(xrAcquireSwapchainImage(sl.swapchains[eye], &acquireInfo, &indices[eye]));
                XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                waitInfo.timeout = XR_INFINITE_DURATION;
                acquiredBoth = acquiredBoth && XR_SUCCEEDED(xrWaitSwapchainImage(sl.swapchains[eye], &waitInfo));
            }
            if (acquiredBoth) {
                // The previous frame's drawing is done by now (its buffers are rewritten below).
                if (sl.submitted) {
                    vkWaitForFences(device, 1, &sl.fence, VK_TRUE, 1'000'000'000ull);
                    vkResetFences(device, 1, &sl.fence);
                    sl.submitted = false;
                }
                std::array<EyeView, 2> views;
                for (int eye = 0; eye < 2; ++eye) {
                    const XrPosef &p = eyes[eye].pose;
                    views[size_t(eye)].pose = {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}, {p.position.x, p.position.y, p.position.z}};
                    views[size_t(eye)].angleLeft = eyes[eye].fov.angleLeft;
                    views[size_t(eye)].angleRight = eyes[eye].fov.angleRight;
                    views[size_t(eye)].angleUp = eyes[eye].fov.angleUp;
                    views[size_t(eye)].angleDown = eyes[eye].fov.angleDown;
                }
                // Its animations at the time this frame is shown.
                roomScene->scene.evaluate(std::chrono::duration<double>(Clock::now() - roomSceneStart).count(), roomSceneState);
                sl.renderer.update(roomSceneState, roomPose, light, views);
                vkResetCommandBuffer(sl.cmd, 0);
                VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                vkBeginCommandBuffer(sl.cmd, &cbbi);
                for (int eye = 0; eye < 2; ++eye) {
                    sl.renderer.record(sl.cmd, eye, indices[eye]);
                    sceneViews[eye].pose = eyes[eye].pose;
                    sceneViews[eye].fov = eyes[eye].fov;
                    sceneViews[eye].subImage.swapchain = sl.swapchains[eye];
                    sceneViews[eye].subImage.imageRect = {{0, 0}, {int32_t(sl.width), int32_t(sl.height)}};
                    sceneViews[eye].subImage.imageArrayIndex = 0;
                }
                vkEndCommandBuffer(sl.cmd);
                VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                submit.commandBufferCount = 1;
                submit.pCommandBuffers = &sl.cmd;
                sl.submitted = vkQueueSubmit(queue, 1, &submit, sl.fence) == VK_SUCCESS;
            }
            for (int eye = 0; eye < 2; ++eye) {
                XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                xrReleaseSwapchainImage(sl.swapchains[eye], &releaseInfo);
            }
            if (acquiredBoth && canAdd()) {
                sceneProjection.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                sceneProjection.space = space;
                sceneProjection.viewCount = 2;
                sceneProjection.views = sceneViews;
                headers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&sceneProjection));
            }
        }
    }
    const auto addChrome = [&](const Spatial::SpatialWindow &window, const Chrome &c) {
        const int windowId = window.windowId;
        const float radius = layout.curveRadius(window);
        // On the window's surface (on a curved window: on its curve, facing its axis); bars along the curve bend with it.
        const auto part = [&](int p, const Spatial::FrameRect &r, bool bends = false) {
            const auto layer = layers.find(chromeLayer(windowId, p));
            if (layer == layers.end() || !layer->second.hasImage) {
                return;
            }
            const bool glass = p == kMenuPart; // the menu's glass is frosted (the bars are too thin to show it)
            if (bends && radius > 0.0f) {
                addArc(layer->second, c.surface, radius, r.x, r.y, r.width, r.height, 0.002f, base, glass);
            } else {
                addQuad(layer->second, layout.pointOn(window, r.x, r.y, 0.002f), {r.width, r.height}, base, glass);
            }
        };
        // The strips along the top and bottom bend with a curved window; the side's is as narrow as a bar.
        part(kBottomStrip, c.bottomStrip, true);
        part(kMenuPart, c.frame.menu);
        part(kSideStrip, c.sideStrip);
        part(kTopStrip, c.topStrip, true);
        if (c.frame.aspectsShown && c.aspectArt) {
            part(kAspectPart, c.frame.aspectBar);
        }
        if (statsShown(windowId, c) && !c.statsArt.isEmpty() && resizable(window)) {
            // Above the resize button, its right edge at the button's.
            const float u = c.frame.unit;
            const float w = FrameArt::kStatsWidth * u;
            const float h = FrameArt::kStatsHeight * u;
            const Spatial::FrameRect &r = c.frame.resize;
            part(kStatsPart, {r.x + r.width / 2.0f - w / 2.0f, r.y + r.height / 2.0f + 0.014f * u + h / 2.0f, w, h});
        }
        const int button = menuIndex(c.hovered);
        if (button >= 0 && c.labelArt == labelFor(windowId, c.hovered)) {
            const float u = c.frame.unit;
            const float w = FrameArt::kLabelWidth * u;
            part(kLabelPart, {c.frame.menu.x - c.frame.menu.width / 2.0f - 0.012f * u - w / 2.0f, c.frame.buttons[button].y, w,
                              FrameArt::kLabelHeight * u});
        }
    };
    // Layers are not depth tested: farther windows first so nearer ones cover them, the held window last (on top).
    std::vector<const WindowPlacement *> order;
    for (const WindowPlacement &window : taken.windows) {
        order.push_back(&window);
    }
    if (!options.viewLocked) {
        const auto rank = [&](const WindowPlacement *w) {
            const auto placed = layout.windows().find(w->windowId);
            const float distance = placed == layout.windows().end() ? 0.0f : (placed->second.pose.position - head.position).length();
            return std::pair{w->windowId == layout.grabbedWindow(), -distance};
        };
        std::stable_sort(order.begin(), order.end(), [&](const WindowPlacement *a, const WindowPlacement *b) {
            return rank(a) < rank(b);
        });
    }
    for (const WindowPlacement *windowPtr : order) {
        const WindowPlacement &window = *windowPtr;
        // The window's place: from the layout in the room, or (debug) fixed to the view.
        Spatial::Pose windowPose;
        float scale = 1.0f;
        if (options.viewLocked) {
            const float angle = angles.at(window.windowId);
            windowPose = {Spatial::Quat::fromYaw(-angle), {options.distance * std::sin(angle), 0.0f, -options.distance * std::cos(angle)}};
        } else {
            const auto placed = layout.windows().find(window.windowId);
            if (placed == layout.windows().end()) {
                continue;
            }
            if (placed->second.minimized) {
                continue; // hidden: neither it nor its frame
            }
            windowPose = layout.surfacePose(placed->second);
            scale = placed->second.scale;
        }
        const float ppm = options.pixelsPerMeter / scale;
        // Larger while its 3D film fills it (SpatialWindow::stretchX): its surfaces' places and sizes with it.
        float stretchX = 1.0f;
        float stretchY = 1.0f;
        if (!options.viewLocked) {
            if (const auto placed = layout.windows().find(window.windowId); placed != layout.windows().end()) {
                stretchX = placed->second.stretchX;
                stretchY = placed->second.stretchY;
            }
        }
        // Curved: every surface a piece of the window's cylinder.
        float radius = 0.0f;
        if (!options.viewLocked && cylinderLayers) {
            if (const auto placed = layout.windows().find(window.windowId); placed != layout.windows().end()) {
                radius = layout.curveRadius(placed->second);
            }
        }
        // Home fades every window out; cinema mode the others.
        const int cinema = layout.cinemaWindow();
        quadFade = options.viewLocked ? 1.0f
                                      : (1.0f - homeFade) * (cinema && !shownInCinema(window.windowId) ? 1.0f - cinemaFade : 1.0f) * (1.0f - liveViewFade);
        // Its 3D, while it is on and set up: the 3D film's two pictures found in it, each eye its own.
        static const QString testStereo = qEnvironmentVariable("RIFT_HOME_TEST_STEREO"); // desk checks: every window in this 3D
        const auto placedForStereo = layout.windows().find(window.windowId);
        if (!testStereo.isEmpty()) {
            stereoNow = testStereo == QLatin1String("side") ? Spatial::Stereo::SideBySide
                : testStereo == QLatin1String("top")        ? Spatial::Stereo::TopBottom
                                                            : Spatial::Stereo::Off;
        } else {
            stereoNow = placedForStereo != layout.windows().end() && !options.viewLocked && placedForStereo->second.video3d
                ? placedForStereo->second.stereo
                : Spatial::Stereo::Off;
        }
        // Only the film's own surface is split between the eyes; the window's others (a page around its video, a popup)
        // show whole to both (desk checks' RIFT_HOME_TEST_STEREO: every surface).
        const Spatial::Stereo windowStereo = stereoNow;
        uint64_t filmSurface = 0;
        if (testStereo.isEmpty()) {
            if (const auto film = video3dWindows.find(window.windowId); film != video3dWindows.end()) {
                filmSurface = film->second.surface;
            }
        }
        const auto stereoOf = [&](uint64_t surfaceId) {
            return testStereo.isEmpty() && surfaceId != filmSurface ? Spatial::Stereo::Off : windowStereo;
        };
        stretchedNow = stretchX != 1.0f || stretchY != 1.0f;
        // A 2D video made 3D: its video's surface, each eye from its own swapchain (once the first pair is made).
        convertedNow = nullptr;
        convertedEyes = nullptr;
        if (stereoNow == Spatial::Stereo::Off) {
            if (const Video3dWindow *converted = convertedWindow(window.windowId)) {
                if (const auto layer = layers.find(converted->surface); layer != layers.end()) {
                    convertedNow = &layer->second;
                    convertedEyes = converted;
                }
            }
        }
        // How much of the window goes out this frame (its surfaces with a picture, by area): a window losing most of it
        // for a frame or two is a hole the user sees (the log says which surfaces had none, and why).
        int64_t sentArea = 0;
        QStringList missing;
        for (const SurfacePlacement &surface : window.surfaces) {
            const auto it = layers.find(surface.surfaceId);
            const int64_t area = int64_t(surface.width) * surface.height;
            if (it == layers.end() || !it->second.hasImage) {
                if (area * 50 >= int64_t(window.width) * window.height) {
                    missing << QStringLiteral("%1 (%2x%3, %4)").arg(surface.surfaceId).arg(surface.width).arg(surface.height)
                                   .arg(it == layers.end() ? QStringLiteral("no layer") : QStringLiteral("no picture yet"));
                }
                continue;
            }
            sentArea += area;
        }
        {
            WindowSent &was = windowSent[window.windowId];
            const bool sameSize = was.width == window.width && was.height == window.height;
            if (sameSize && was.area > 0 && sentArea * 3 < was.area * 2) {
                if (was.lowFrames++ == 0 && windowHolesTold < 2000) {
                    ++windowHolesTold;
                    qCInfo(lcXr).noquote() << "window" << window.windowId << "sent" << QString::number(100.0 * double(sentArea) / double(was.area), 'f', 0)
                                           << "% of its picture of the frame before; without one:" << (missing.isEmpty() ? QStringLiteral("none") : missing.join(QStringLiteral(", ")));
                }
            } else {
                if (was.lowFrames > 0 && windowHolesTold < 2000) {
                    qCInfo(lcXr).noquote() << "window" << window.windowId << "whole again after" << was.lowFrames << "frame(s)";
                }
                was.lowFrames = 0;
                was.area = sentArea;
            }
            was.width = window.width;
            was.height = window.height;
        }
        if (video3dRecorder && video3dRecorder->dataWanted()) {
            if (const auto film = video3dWindows.find(window.windowId); film != video3dWindows.end()) {
                layersRecordedFor = &film->second;
            }
        }
        for (const SurfacePlacement &surface : window.surfaces) {
            const auto it = layers.find(surface.surfaceId);
            if (it == layers.end() || !it->second.hasImage) {
                continue;
            }
            surfaceNow = surface.surfaceId;
            const float lx = (surface.x + surface.width / 2.0f - window.width / 2.0f) / ppm * stretchX;
            const float ly = -(surface.y + surface.height / 2.0f - window.height / 2.0f) / ppm * stretchY;
            const float width = surface.width / ppm * stretchX;
            const float height = surface.height / ppm * stretchY;
            stereoNow = stereoOf(surface.surfaceId);
            // Settings' window is glass too (its translucent background frosted).
            const bool glass = window.appId == "org.rifthome.settings";
            if (radius > 0.0f) {
                addArc(it->second, windowPose, radius, lx, ly, width, height, 0.0f, base, glass);
                continue;
            }
            const Spatial::Pose pose{windowPose.orientation, windowPose.transform({lx, ly, 0.0f})};
            addQuad(it->second, pose, {width, height}, options.viewLocked ? viewSpace : base, glass);
        }
        stereoNow = Spatial::Stereo::Off; // its frame and the rest: both eyes
        stretchedNow = false;
        convertedNow = nullptr;
        convertedEyes = nullptr;
        layersRecordedFor = nullptr;
        surfaceNow = 0;
        // Its frame, while it shows: drawn with its window, so nearer windows cover it. While the keyboard is open, the
        // window it types into shows its grab bar (dim): where the keys go.
        const auto framed = chrome.find(window.windowId);
        if (cinema && !shownInCinema(window.windowId)) {
            continue; // no frames for the hidden windows
        }
        const auto placedWindow = layout.windows().find(window.windowId);
        if (!options.viewLocked && framed != chrome.end() && framed->second.visible && placedWindow != layout.windows().end()) {
            addChrome(placedWindow->second, framed->second);
        }
        // While the keyboard is open, a neon blue dot above the window its keys go to (the dim grab bar
        // was not noticed).
        const auto dot = layers.find(kFocusDotLayer);
        if (!options.viewLocked && framed != chrome.end() && placedWindow != layout.windows().end() && keyboardOpen && window.focused
            && dot != layers.end() && dot->second.hasImage) {
            // Above the curvature slider (both at the top's middle).
            const Spatial::FrameLayout &f = framed->second.frame;
            const float size = 0.075f * f.unit;
            addQuad(dot->second, layout.pointOn(placedWindow->second, 0.0f, f.windowHeight / 2.0f + 0.095f * f.unit, 0.003f), {size, size}, base);
        }
    }
    quadFade = homeSearching ? 1.0f : 1.0f - homeFade; // the keyboard goes with the windows while home is open, unless it types into its search
    // The keyboard over the windows, the keys under the rays lit.
    const auto keyboardLayer = layers.find(kKeyboardLayer);
    if (keyboardOpen && !options.viewLocked && !liveView && keyboardLayer != layers.end() && keyboardLayer->second.hasImage) {
        addQuad(keyboardLayer->second, keyboardPose, {keyboard.width(), keyboard.height()}, base, true);
        const auto bar = layers.find(kKeyboardBarLayer);
        if (bar != layers.end() && bar->second.hasImage) {
            const float y = -keyboard.height() / 2.0f - kKeyboardBarGap;
            addQuad(bar->second, {keyboardPose.orientation, keyboardPose.transform({0.0f, y, 0.0f})},
                    {kKeyboardBarWidth, Spatial::FrameLayout::kBarThickness}, base);
        }
        for (int h = 0; h < 2; ++h) {
            const int key = keyHeld[h] >= 0 ? keyHeld[h] : (keyHits[h] ? keyHits[h]->key : -1);
            const auto highlight = layers.find(keyHeld[h] >= 0 ? kKeyPressLayer : kKeyHoverLayer);
            if (key >= 0 && highlight != layers.end() && highlight->second.hasImage) {
                const Spatial::KeyRect &r = keyboard.rects()[size_t(key)];
                addQuad(highlight->second, {keyboardPose.orientation, keyboardPose.transform({r.x, r.y, 0.002f})}, {r.width, r.height}, base);
            }
        }
    }
    // Home: the app icons floating in the room, the one under the ray larger; it fades in as the windows fade out.
    quadFade = homeFade;
    const auto launcherLayer = layers.find(kLauncherLayer);
    if (homeFade > 0.0f && !options.viewLocked && !liveView && launcherLayer != layers.end() && launcherLayer->second.hasImage
        && launcherArtPage == launcherPage) {
        addQuad(launcherLayer->second, launcherPose, {Spatial::LauncherGrid::width(), Spatial::LauncherGrid::height()}, base);
        const auto plate = layers.find(kHomePlateLayer);
        const int hovered = homeHovered();
        if (hovered >= 0 && hovered == homePlateArt && plate != layers.end() && plate->second.hasImage) {
            float x = 0.0f;
            float y = 0.0f;
            Spatial::LauncherGrid::cellCentre(hovered % Spatial::LauncherGrid::kPerPage, x, y);
            const float grown = cellPressed[0] >= 0 || cellPressed[1] >= 0 ? 1.08f : 1.18f;
            const float size = Spatial::LauncherGrid::kPlate * grown * 240.0f / 190.0f;
            addQuad(plate->second, {launcherPose.orientation, launcherPose.transform({x, y + 0.03f + 0.004f, 0.01f})}, {size, size}, base);
        }
        // The running app's card under a ray, lit.
        for (int h = 0; h < 2; ++h) {
            const int card = cardPressed[h] >= 0 ? cardPressed[h] : cellHits[h] ? cellHits[h]->card : -1;
            const auto highlight = layers.find(cardPressed[h] >= 0 ? kKeyPressLayer : kKeyHoverLayer);
            if (card >= 0 && highlight != layers.end() && highlight->second.hasImage) {
                float cx, cy, cw, ch;
                Spatial::LauncherGrid::card(card, int(runningWindows.size()), cx, cy, cw, ch);
                addQuad(highlight->second, {launcherPose.orientation, launcherPose.transform({cx, cy, 0.006f})}, {cw, ch}, base);
            }
        }
    }
    quadFade = 1.0f;
    // The dock, the item under each ray lit.
    const auto dockLayer = layers.find(kDockLayer);
    if (dockOpen && !options.viewLocked && !liveView && dockLayer != layers.end() && dockLayer->second.hasImage) {
        addQuad(dockLayer->second, dockPose, {Spatial::DockLayout::width(), Spatial::DockLayout::height()}, base, true);
        const auto dockBar = layers.find(kDockBarLayer);
        if (dockBar != layers.end() && dockBar->second.hasImage) {
            addQuad(dockBar->second, {dockPose.orientation, dockPose.transform({0.0f, -Spatial::DockLayout::height() / 2.0f - kDockBarGap, 0.0f})},
                    {kDockBarWidth, Spatial::FrameLayout::kBarThickness}, base);
        }
        for (int h = 0; h < 2; ++h) {
            const Spatial::DockItem item = dockPressed[h] != Spatial::DockItem::None ? dockPressed[h]
                : dockHits[h]                                                    ? dockHits[h]->item
                                                                                 : Spatial::DockItem::None;
            const auto highlight = layers.find(dockPressed[h] != Spatial::DockItem::None ? kKeyPressLayer : kKeyHoverLayer);
            if (item != Spatial::DockItem::None && highlight != layers.end() && highlight->second.hasImage) {
                const Spatial::FrameRect r = Spatial::DockLayout::rect(item);
                addQuad(highlight->second, {dockPose.orientation, dockPose.transform({r.x, r.y, 0.002f})}, {r.width, r.height}, base);
            }
        }
    }
    // Notifications: the dock's list above it, the newest's card above the dock's place.
    const auto noteList = layers.find(kNoteListLayer);
    if (dockOpen && notesOpen && !options.viewLocked && !liveView && noteList != layers.end() && noteList->second.hasImage && noteListArt
        && std::get<0>(*noteListArt) == noteRevision) {
        addQuad(noteList->second, noteListPose(),
                {Spatial::NotificationLayout::listWidth(), Spatial::NotificationLayout::listHeight(int(notes.size()), noteListActions())}, base, true);
    }
    const auto noteCardLayer = layers.find(kNoteCardLayer);
    if (noteCardShown() && !options.viewLocked && !liveView && noteCardLayer != layers.end() && noteCardLayer->second.hasImage && noteCardArt
        && std::get<0>(*noteCardArt) == noteRevision) {
        addQuad(noteCardLayer->second, noteCardPose, {Spatial::NotificationLayout::kCardWidth, Spatial::NotificationLayout::cardHeight(noteCardActions())}, base, true);
    }
    // A short message (game mode's way out), for its few seconds.
    const auto hint = layers.find(kHintLayer);
    if (hintUntil && Clock::now() < *hintUntil && !options.viewLocked && hint != layers.end() && hint->second.hasImage) {
        // As tall as its card (FrameArt::hintCard: its text's height), from the picture shown (painted apart, it can lag).
        const SurfaceLayer &card = hint->second;
        const float height = card.width > 0 ? Spatial::NotificationLayout::kCardWidth * float(card.height) / float(card.width)
                                            : Spatial::NotificationLayout::kCardHeight;
        addQuad(card, hintPose, {Spatial::NotificationLayout::kCardWidth, height}, base, true);
    }
    // Beams from the controllers and cursors where they meet a window.
    const auto beam = layers.find(kBeamLayer);
    const auto cursor = layers.find(kCursorLayer);
    for (int h = 0; h < 2 && !options.viewLocked && !liveView; ++h) {
        if (!hands[h].tracked) {
            continue;
        }
        const Spatial::Vec3 origin = hands[h].aim.position;
        const Spatial::Vec3 direction = hands[h].aim.forward();
        const float length = hits[h] ? hits[h]->distance
            : chromeHits[h]          ? chromeHits[h]->distance
            : keyHits[h]             ? keyHits[h]->distance
            : cellHits[h]            ? cellHits[h]->distance
            : dockHits[h]            ? dockHits[h]->distance
            : noteHits[h]            ? noteHits[h]->distance
                                     : 2.0f;
        if (beam != layers.end() && beam->second.hasImage) {
            const Spatial::Vec3 centre = origin + direction * (length / 2.0f);
            const Spatial::Vec3 toEye = head.position - centre;
            Spatial::Vec3 z = (toEye - direction * toEye.dot(direction)).normalized();
            if (z.length() < 0.5f) {
                z = direction.cross({0.0f, 1.0f, 0.0f}).normalized();
            }
            const Spatial::Vec3 x = direction.cross(z);
            addQuad(beam->second, {Spatial::Quat::fromBasis(x, direction, z), centre}, {options.pointerWidth, length}, base);
        }
        if (dockHits[h] && cursor != layers.end() && cursor->second.hasImage) {
            const float size = std::clamp(dockHits[h]->distance * 0.012f, 0.006f, 0.05f);
            addQuad(cursor->second, {dockPose.orientation, dockHits[h]->point + dockPose.orientation.rotate({0.0f, 0.0f, 0.004f})},
                    {size, size}, base);
        }
        if (noteHits[h] && cursor != layers.end() && cursor->second.hasImage) {
            const float size = std::clamp(noteHits[h]->distance * 0.012f, 0.006f, 0.05f);
            const Spatial::Quat facing = noteHits[h]->card ? noteCardPose.orientation : noteListPose().orientation;
            addQuad(cursor->second, {facing, noteHits[h]->point + facing.rotate({0.0f, 0.0f, 0.004f})}, {size, size}, base);
        }
        if (cellHits[h] && cursor != layers.end() && cursor->second.hasImage) {
            const float size = std::clamp(cellHits[h]->distance * 0.012f, 0.006f, 0.05f);
            addQuad(cursor->second, {launcherPose.orientation, cellHits[h]->point + launcherPose.orientation.rotate({0.0f, 0.0f, 0.004f})},
                    {size, size}, base);
        }
        if (keyHits[h] && !hits[h] && !chromeHits[h] && cursor != layers.end() && cursor->second.hasImage) {
            const float size = std::clamp(keyHits[h]->distance * 0.012f, 0.006f, 0.05f);
            addQuad(cursor->second, {keyboardPose.orientation, keyHits[h]->point + keyboardPose.orientation.rotate({0.0f, 0.0f, 0.004f})},
                    {size, size}, base);
        }
        const int pointed = hits[h] ? hits[h]->windowId : chromeHits[h] ? chromeHits[h]->windowId : 0;
        // A drag and drop in progress: what it carries, just below and right of the cursor (or at the ray's end off the
        // windows), so the user sees something is held.
        const auto badge = layers.find(kDragLayer);
        if (h == activeHand && bridge.dragging() && badge != layers.end() && badge->second.hasImage) {
            const auto placed = pointed && hits[h] ? layout.windows().find(pointed) : layout.windows().end();
            if (placed != layout.windows().end()) {
                const float size = std::clamp(hits[h]->distance * 0.035f, 0.03f, 0.12f);
                addQuad(badge->second, layout.pointOn(placed->second, hits[h]->localX + size * 0.8f, hits[h]->localY - size * 0.8f, 0.006f), {size, size}, base);
            } else {
                const Spatial::Vec3 end = origin + direction * 1.2f;
                addQuad(badge->second, {facingEye(end), end}, {0.045f, 0.045f}, base);
            }
        }
        if (pointed && cursor != layers.end() && cursor->second.hasImage) {
            const auto placed = layout.windows().find(pointed);
            if (placed != layout.windows().end()) {
                // On the window's surface where the ray meets it (curved or flat), a little in front.
                const float distance = hits[h] ? hits[h]->distance : chromeHits[h]->distance;
                const float x = hits[h] ? hits[h]->localX : chromeHits[h]->localX;
                const float y = hits[h] ? hits[h]->localY : chromeHits[h]->localY;
                const float size = std::clamp(distance * 0.012f, 0.008f, 0.05f);
                addQuad(cursor->second, layout.pointOn(placed->second, x, y, 0.004f), {size, size}, base);
            }
        }
    }
    // The controllers in the room: where they are, for both eyes, over everything else (they are the nearest things).
    XrCompositionLayerProjection controllerProjection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView controllerViews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerHdrMNDX controllerHdr{XR_TYPE_COMPOSITION_LAYER_HDR_MNDX};
    const Clock::time_point controllersStart = Clock::now();
    if (controllerLayer && controllerLayer->renderer.ready() && frameState.shouldRender) {
        std::vector<DrawnController> drawn;
        if (testControllers) {
            // Desk checks: both as one sees them looking down at one's hands holding them ahead, like Vive wands:
            // the handle 60 degrees up, seen from about 42 degrees above. The headset lies still, so the
            // pose is turned by the difference instead: 15 degrees below the view, the handles nearly upright to it (87
            // degrees, tops a little away), the top faces in sight; turned a little to each other.
            XrSpaceLocation viewLocation{XR_TYPE_SPACE_LOCATION};
            if (XR_SUCCEEDED(xrLocateSpace(viewSpace, space, frameState.predictedDisplayTime, &viewLocation))) {
                const Spatial::Pose eyes = toPose(viewLocation.pose);
                for (int h = 0; h < 2; ++h) {
                    const float side = h == 0 ? -1.0f : 1.0f;
                    const Spatial::Quat turn = Spatial::Quat::fromYaw(side * 0.25f) * Spatial::Quat::fromPitch(1.52f);
                    drawn.push_back({h == 0, {eyes.orientation * turn, eyes.transform({side * 0.11f, -0.08f, -0.30f})}});
                }
            }
        } else if (!options.deskView) {
            for (int h = 0; h < 2; ++h) {
                // A controller at rest goes with its ray (Settings: hidden after so many seconds): neither blocks a
                // film. It comes back with the ray, at a move or a button.
                if (hands[h].gripTracked && !handRest[h].hidden) {
                    drawn.push_back({h == 0, hands[h].grip});
                }
            }
        }
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
        locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locate.displayTime = frameState.predictedDisplayTime;
        locate.space = space; // the room's (LOCAL), as the grips: a projection layer in VIEW space is not shown so
        XrViewState viewState{XR_TYPE_VIEW_STATE};
        XrView eyes[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t located = 0;
        const XrViewStateFlags needed = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        const XrResult locatedViews = drawn.empty() ? XR_SUCCESS : xrLocateViews(session, &locate, &viewState, 2, &located, eyes);
        const bool resting = (hands[0].gripTracked && handRest[0].hidden) || (hands[1].gripTracked && handRest[1].hidden);
        const QString state = drawn.empty() && resting       ? QStringLiteral("none drawn (at rest, hidden with their rays)")
            : drawn.empty()                                   ? QStringLiteral("none tracked")
            : XR_FAILED(locatedViews) || located != 2         ? QStringLiteral("eyes not located (%1)").arg(int(locatedViews))
            : (viewState.viewStateFlags & needed) != needed ? QStringLiteral("eyes' poses not valid (flags %1)").arg(viewState.viewStateFlags)
                                                            : QStringLiteral("%1 drawn").arg(drawn.size());
        if (state != controllerState) {
            controllerState = state;
            qCInfo(lcXr).noquote() << "controllers:" << state;
        }
        if (!drawn.empty() && XR_SUCCEEDED(locatedViews) && located == 2 && (viewState.viewStateFlags & needed) == needed) {
            ControllerLayer &cl = *controllerLayer;
            uint32_t indices[2] = {0, 0};
            bool acquiredBoth = true;
            for (int eye = 0; eye < 2 && acquiredBoth; ++eye) {
                XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                acquiredBoth = XR_SUCCEEDED(xrAcquireSwapchainImage(cl.swapchains[eye], &acquireInfo, &indices[eye]));
                XrSwapchainImageWaitInfo waitInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                waitInfo.timeout = XR_INFINITE_DURATION;
                acquiredBoth = acquiredBoth && XR_SUCCEEDED(xrWaitSwapchainImage(cl.swapchains[eye], &waitInfo));
            }
            if (acquiredBoth) {
                // The previous frame's drawing is long done by now; this frame's is not waited for (the runtime's own
                // work on the images follows it on the same queue).
                if (cl.submitted) {
                    vkWaitForFences(device, 1, &cl.fence, VK_TRUE, 1'000'000'000ull);
                    vkResetFences(device, 1, &cl.fence);
                    cl.submitted = false;
                }
                vkResetCommandBuffer(cl.cmd, 0);
                VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                vkBeginCommandBuffer(cl.cmd, &cbbi);
                for (int eye = 0; eye < 2; ++eye) {
                    const XrPosef &p = eyes[eye].pose;
                    EyeView view;
                    view.pose = {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}, {p.position.x, p.position.y, p.position.z}};
                    view.angleLeft = eyes[eye].fov.angleLeft;
                    view.angleRight = eyes[eye].fov.angleRight;
                    view.angleUp = eyes[eye].fov.angleUp;
                    view.angleDown = eyes[eye].fov.angleDown;
                    cl.renderer.record(cl.cmd, eye, indices[eye], view, drawn);
                    controllerViews[eye].pose = eyes[eye].pose;
                    controllerViews[eye].fov = eyes[eye].fov;
                    controllerViews[eye].subImage.swapchain = cl.swapchains[eye];
                    controllerViews[eye].subImage.imageRect = {{0, 0}, {int32_t(cl.width), int32_t(cl.height)}};
                    controllerViews[eye].subImage.imageArrayIndex = 0;
                }
                vkEndCommandBuffer(cl.cmd);
                VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                submit.commandBufferCount = 1;
                submit.pCommandBuffers = &cl.cmd;
                cl.submitted = vkQueueSubmit(queue, 1, &submit, cl.fence) == VK_SUCCESS;
            }
            for (int eye = 0; eye < 2; ++eye) {
                XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                xrReleaseSwapchainImage(cl.swapchains[eye], &releaseInfo);
            }
            if (acquiredBoth && canAdd()) {
                controllerProjection.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                controllerProjection.space = space;
                controllerProjection.viewCount = 2;
                controllerProjection.views = controllerViews;
                if (cl.hdr) {
                    // Linear light, 1.0 = the room's white; no metadata: the runtime maps by the highlights it measures.
                    controllerHdr.transfer = XR_HDR_TRANSFER_LINEAR_MNDX;
                    controllerHdr.primaries = XR_HDR_PRIMARIES_BT709_MNDX;
                    controllerProjection.next = &controllerHdr;
                }
                headers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&controllerProjection));
            }
        }
    }
    controllerTime.add(msSince(controllersStart));
    // The lens test: only it (black around), each eye's picture straight ahead of that eye, on its lens's axis where the
    // lens is sharpest, fixed to the head; both eyes' lines of sight parallel, as for something far away.
    XrCompositionLayerQuad lensQuads[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}};
    if (lensTest != LensTest::Off) {
        headers.clear();
        const auto lens = layers.find(kLensTestLayer);
        if (lensEyesValid && lensDensity > 0.0f && lens != layers.end() && lens->second.hasImage) {
            const SurfaceLayer &layer = lens->second;
            for (int eye = 0; eye < 2; ++eye) {
                XrCompositionLayerQuad &quad = lensQuads[eye];
                quad.space = viewSpace;
                quad.eyeVisibility = eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
                quad.subImage.swapchain = layer.swapchain;
                quad.subImage.imageRect = shownRect(layer);
                quad.pose = toXr({lensEyes[eye].orientation, lensEyes[eye].transform({0.0f, 0.0f, -kLensTestDistance})});
                // kLensTestDegrees across its outer pixels' centres.
                const float side = 2.0f * std::tan(Spatial::radians(FrameArt::kLensTestDegrees / 2.0f)) * float(layer.width) / float(layer.width - 1);
                quad.size = {side * kLensTestDistance, side * kLensTestDistance};
                headers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&quad));
            }
        }
    }
    // RIFT_HOME_TEST_LAYER_CHURN (desk checks of the runtime's composition when what it is given changes): 1, every other
    // frame one layer given twice (the same picture in the same place: nothing to see if composed right); 2, a small
    // swapchain made every frame and the one made three frames before destroyed (never shown).
    static const int churn = qEnvironmentVariableIntValue("RIFT_HOME_TEST_LAYER_CHURN");
    static uint64_t churnFrame = 0;
    static std::deque<XrSwapchain> churnSwapchains;
    if (churn != 0 && churnFrame++ == 0) {
        qCInfo(lcXr) << "test: layer churn" << churn;
    }
    if (churn == 1 && (churnFrame & 1) != 0 && headers.size() > 2) {
        headers.insert(headers.begin() + std::ptrdiff_t(headers.size() / 2), headers[headers.size() / 2]);
    }
    if (churn == 2) {
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        ci.format = VK_FORMAT_R8G8B8A8_SRGB;
        ci.sampleCount = 1;
        ci.width = ci.height = 256;
        ci.faceCount = ci.arraySize = ci.mipCount = 1;
        XrSwapchain made = XR_NULL_HANDLE;
        if (XR_SUCCEEDED(xrCreateSwapchain(session, &ci, &made))) {
            churnSwapchains.push_back(made);
        }
        while (churnSwapchains.size() > 3) {
            xrDestroySwapchain(churnSwapchains.front());
            churnSwapchains.pop_front();
        }
    }
    XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
    endInfo.displayTime = frameState.predictedDisplayTime;
    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endInfo.layerCount = frameState.shouldRender ? uint32_t(headers.size()) : 0;
    endInfo.layers = headers.data();
    const Clock::time_point endStart = Clock::now();
    const XrResult result = xrEndFrame(session, &endInfo);
    {
        // Spare swapchains destroyed after the frame went out (one at most, none while a video plays).
        const Clock::time_point spareStart = Clock::now();
        pruneSpareSwapchains(false);
        spareTime.add(msSince(spareStart));
    }
    endTime.add(msSince(endStart));
    const double work = msSince(frameStart);
    workTime.add(work);
    otherTime.add(work - copyTime.last - controllerTime.last - endTime.last);
    slowFrames += work > 9.0;
    // RIFT_HOME_LOG_SLOW_FRAMES=1 (desk checks): each frame whose own work took more than 9 ms, by stage.
    static const bool logSlow = qEnvironmentVariableIntValue("RIFT_HOME_LOG_SLOW_FRAMES") == 1;
    if (logSlow && work > 9.0) {
        qCInfo(lcXr).noquote() << QStringLiteral("slow frame: %1 ms: copies %2 (layers destroyed %3, recording %4, GPU wait %5), "
                                                 "%6 swapchain(s) made, images made in %7 ms, xrEndFrame %8, the rest %9 (the last eyes' wait %10)")
                                      .arg(work, 0, 'f', 1)
                                      .arg(copyTime.last, 0, 'f', 1)
                                      .arg(destroyTime.last, 0, 'f', 1)
                                      .arg(recordTime.last, 0, 'f', 1)
                                      .arg(copyWaitTime.last, 0, 'f', 1)
                                      .arg(swapchainCount - frameSwapchainsStart)
                                      .arg(imageMakeTime.last, 0, 'f', 1)
                                      .arg(endTime.last, 0, 'f', 1)
                                      .arg(otherTime.last, 0, 'f', 1)
                                      .arg(eyeWaitLast, 0, 'f', 1);
    }
    if (result != lastEndFrame) {
        lastEndFrame = result;
        check(result, "xrEndFrame");
        if (XR_SUCCEEDED(result)) {
            qCInfo(lcXr) << "xrEndFrame accepted" << endInfo.layerCount << "layer(s)";
        }
    }
    ++frames;
    lastLayerCount = endInfo.layerCount;
    // The levels wanted this frame, for the next frame's copies (layers not shown keep theirs: nothing to make again).
    for (auto &[id, layer] : layers) {
        if (const auto w = wanted.find(&layer); w != wanted.end()) {
            layer.wantLevel = w->second;
        }
    }
    // Desk checks: screenshots these many seconds after the first frame (RIFT_HOME_TEST_SCREENSHOT_S, a comma list), the live
    // view on after so many (RIFT_HOME_TEST_LIVE_VIEW_ON_S) and off again after so many (RIFT_HOME_TEST_LIVE_VIEW_OFF_S).
    static const Clock::time_point firstFrame = Clock::now();
    static std::vector<int> testShots = [] {
        std::vector<int> at;
        for (const QString &v : qEnvironmentVariable("RIFT_HOME_TEST_SCREENSHOT_S").split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            at.push_back(v.toInt());
        }
        std::sort(at.begin(), at.end(), std::greater<>());
        return at;
    }();
    if (!testShots.empty() && Clock::now() - firstFrame > std::chrono::seconds(testShots.back())) {
        testShots.pop_back();
        screenshotPending = true;
    }
    static int testLiveViewOn = qEnvironmentVariableIntValue("RIFT_HOME_TEST_LIVE_VIEW_ON_S");
    static int testLiveViewOff = qEnvironmentVariableIntValue("RIFT_HOME_TEST_LIVE_VIEW_OFF_S");
    if (testLiveViewOn > 0 && Clock::now() - firstFrame > std::chrono::seconds(testLiveViewOn)) {
        testLiveViewOn = 0;
        setLiveView(bridge, true);
    }
    if (testLiveViewOff > 0 && Clock::now() - firstFrame > std::chrono::seconds(testLiveViewOff)) {
        testLiveViewOff = 0;
        setLiveView(bridge, false);
    }
    if (screenshotPending) {
        screenshotPending = false;
        saveScreenshot();
    }
    logStats();
}

bool XrCompositor::Impl::readBack(const SurfaceLayer &layer, Readback &out)
{
    // Desk checks (RIFT_HOME_TEST_SCREENSHOT_DIR): a picture through a lens made a pinhole's at its own size (a camera's
    // processor's), its copy as shown (turned as shown), not the camera's own picture. (Its twice-as-big copy read back
    // lost the GPU device: not read.)
    static const bool desk = qEnvironmentVariableIsSet("RIFT_HOME_TEST_SCREENSHOT_DIR");
    out.shown = desk && layer.lens.has_value() && layer.scaledImage != VK_NULL_HANDLE && layer.scaledWidth == layer.width
        && layer.scaledHeight == layer.height;
    const VkImage from = out.shown ? layer.scaledImage : layer.passImage;
    out.half = layer.storage == VK_FORMAT_R16G16B16A16_SFLOAT;
    out.width = out.shown ? layer.scaledWidth : layer.width;
    out.height = out.shown ? layer.scaledHeight : layer.height;
    out.size = VkDeviceSize(layer.width) * layer.height * (out.half ? 8 : 4);
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = out.size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(device, &bci, nullptr, &out.buffer) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, out.buffer, &requirements);
    const int32_t type = readBackMemoryType(requirements.memoryTypeBits);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = requirements.size;
    mai.memoryTypeIndex = uint32_t(std::max(type, 0));
    if (type < 0 || vkAllocateMemory(device, &mai, nullptr, &out.memory) != VK_SUCCESS) {
        vkDestroyBuffer(device, out.buffer, nullptr);
        out.buffer = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(device, out.buffer, out.memory, 0);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer copy = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(device, &cbai, &copy);
    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(copy, &cbbi);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {uint32_t(out.width), uint32_t(out.height), 1};
    vkCmdCopyImageToBuffer(copy, from, VK_IMAGE_LAYOUT_GENERAL, out.buffer, 1, &region); // both stay GENERAL
    vkEndCommandBuffer(copy);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &copy;
    vkQueueSubmit(queue, 1, &submit, fence);
    vkWaitForFences(device, 1, &fence, VK_TRUE, 1'000'000'000ull);
    vkResetFences(device, 1, &fence);
    vkFreeCommandBuffers(device, pool, 1, &copy);
    return true;
}

void XrCompositor::Impl::saveLayerDump(const QString &dir)
{
    if (!QDir().mkpath(dir)) {
        return;
    }
    QString list;
    int saved = 0;
    for (auto &[id, layer] : layers) {
        if (!layer.hasImage || layer.passImage == VK_NULL_HANDLE || layer.width * layer.height < 128 * 128) {
            continue; // nothing drawn yet, or a small piece of art
        }
        Readback read;
        if (!readBack(layer, read)) {
            continue;
        }
        // Written to disk off the frame thread (a 4K HDR layer is 66 MB, a PNG takes a while to encode: the windows
        // stood still for that long), straight from the read-back memory, which goes with it.
        const QString base = dir + QStringLiteral("/layer%1").arg(id);
        freeLater([device = device, read, base] {
            void *data = nullptr;
            if (vkMapMemory(device, read.memory, 0, read.size, 0, &data) == VK_SUCCESS) {
                if (read.half) {
                    // As RiftLinux's output captures (RLOF: magic, width, height, RGBA half floats, rows top down).
                    QFile file(base + QStringLiteral(".rlof"));
                    if (file.open(QIODevice::WriteOnly)) {
                        const uint32_t header[3] = {0x464F4C52u, uint32_t(read.width), uint32_t(read.height)};
                        file.write(reinterpret_cast<const char *>(header), sizeof(header));
                        file.write(static_cast<const char *>(data), qint64(read.size));
                    }
                } else {
                    QImage(static_cast<const uchar *>(data), read.width, read.height, read.width * 4, QImage::Format_RGBA8888)
                        .save(base + QStringLiteral(".png"));
                }
                vkUnmapMemory(device, read.memory);
            }
            vkFreeMemory(device, read.memory, nullptr);
            vkDestroyBuffer(device, read.buffer, nullptr);
        });
        ++saved;
        list += QStringLiteral("layer%1 %2x%3 %4 %5\n").arg(id).arg(layer.width).arg(layer.height)
                    .arg(read.half ? QStringLiteral("rgba16f") : QStringLiteral("rgba8"), Color::describe(layer.hdr.transfer));
    }
    QFile listFile(dir + QStringLiteral("/layers.txt"));
    if (listFile.open(QIODevice::WriteOnly)) {
        listFile.write(list.toUtf8());
    }
    qCInfo(lcXr).noquote() << "screenshot: layer dump," << saved << "layer(s) to" << dir;
}

void XrCompositor::Impl::saveScreenshot()
{
    // Desk checks (RIFT_HOME_TEST_SCREENSHOT_DIR): written there, Rift Home's own drawing (the runtime's is black while the
    // headset is not worn).
    const QString testDir = qEnvironmentVariable("RIFT_HOME_TEST_SCREENSHOT_DIR");
    const QString stem = (testDir.isEmpty() ? QStandardPaths::writableLocation(QStandardPaths::PicturesLocation) + QStringLiteral("/RiftHome/screenshots")
                                            : testDir)
        + QLatin1Char('/') + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"));
    if (!QDir().mkpath(QFileInfo(stem).absolutePath())) {
        return;
    }
    if (qEnvironmentVariableIntValue("RIFT_HOME_SCREENSHOT_LAYERS") > 0) {
        saveLayerDump(stem);
    }
    // What the user sees: the frame's layers in the order they went out (back to front), each with the pixels of its
    // image read back once (the cursor and the art are shown more than once), the controllers left out.
    struct Job {
        VkDevice device = VK_NULL_HANDLE;
        Xr::ViewShot::Camera camera;
        std::vector<Xr::ViewShot::Layer> layers;
        std::vector<size_t> source; //!< for each layer, its read-back
        std::vector<XrRect2Di> rects; //!< for each layer, the part of its read-back shown (none: all)
        std::vector<std::array<float, 4>> parts; //!< for each layer, the share of that one eye sees (3D)
        std::vector<Readback> reads;
        std::vector<Xr::ViewShot::Decode> decodes;
        QString path;
    };
    auto job = std::make_shared<Job>();
    job->device = device;
    job->path = stem + QStringLiteral(".png");
    job->camera.pose = roomHead;
    job->camera.horizontalFovDegrees = 100.0f;
    job->camera.width = 2560;
    job->camera.height = 1600;
    std::unordered_map<const SurfaceLayer *, size_t> known;
    for (const ShotLayer &shot : shotLayers) {
        const SurfaceLayer &layer = *shot.layer;
        if (!layer.hasImage || layer.passImage == VK_NULL_HANDLE || layer.width <= 0 || layer.height <= 0) {
            continue;
        }
        auto [it, added] = known.try_emplace(&layer, job->reads.size());
        if (added) {
            Readback read;
            if (!readBack(layer, read)) {
                known.erase(it);
                continue;
            }
            Xr::ViewShot::Decode decode;
            const bool pq = hdrExtension && layer.hdr.transfer == Color::LayerTransfer::Pq;
            if (read.half) {
                decode.encoding = pq ? Xr::ViewShot::Encoding::HalfPq : Xr::ViewShot::Encoding::HalfLinear;
            } else {
                decode.encoding = layer.format == VK_FORMAT_R8G8B8A8_SRGB ? Xr::ViewShot::Encoding::Srgb8 : Xr::ViewShot::Encoding::Unorm8;
            }
            decode.referenceWhiteNits = hdrExtension ? layer.hdr.referenceWhiteNits : 0.0f;
            decode.bt2020 = hdrExtension && layer.hdr.primaries == Color::LayerPrimaries::Bt2020;
            job->reads.push_back(read);
            job->decodes.push_back(decode);
        }
        Xr::ViewShot::Layer out;
        out.kind = shot.kind;
        out.pose = shot.pose;
        out.headLocked = shot.headLocked;
        out.width = shot.width;
        out.height = shot.height;
        out.radius = shot.radius;
        out.centralAngle = shot.centralAngle;
        out.aspectRatio = shot.aspectRatio;
        out.upperAngle = shot.upperAngle;
        out.lowerAngle = shot.lowerAngle;
        out.blend = layer.alpha;
        out.blurRadians = shot.blurRadians;
        out.blurSaturation = shot.blurSaturation;
        std::copy(std::begin(shot.blurTint), std::end(shot.blurTint), std::begin(out.blurTint));
        out.blurMaskAlpha = shot.blurMaskAlpha;
        std::copy(std::begin(shot.scale), std::end(shot.scale), std::begin(out.colorScale));
        job->layers.push_back(out);
        job->source.push_back(it->second);
        job->rects.push_back(job->reads[it->second].shown ? shot.rect : XrRect2Di{});
        job->parts.push_back(shot.part);
    }
    // Decoded, drawn and written off the frame thread (a 2560x1600 view of dozens of layers takes a few seconds).
    // The runtime's picture where it takes one (exactly what the headset shows: every layer, its frosted glass and HDR
    // mapping); else Rift Home's own from the layers read back above. The runtime renders from its next frame, so the
    // "saved" card waits for the file, or it would be in the picture.
    screenshotPool->start([job, this, apps = testDir.isEmpty() ? runtimeApps : nullptr] {
        if (apps && apps->canTakeScreenshot()) {
            if (apps->takeScreenshot(job->path.toStdString(), std::chrono::seconds(5))) {
                for (const Readback &read : job->reads) {
                    freeLater([device = job->device, read] {
                        vkFreeMemory(device, read.memory, nullptr);
                        vkDestroyBuffer(device, read.buffer, nullptr);
                    });
                }
                screenshotSaved(job->path);
                return;
            }
            qCInfo(lcXr) << "screenshot: the runtime could not take it, Rift Home draws its own";
        }
        std::vector<std::shared_ptr<const Xr::ViewShot::Texture>> textures;
        for (size_t i = 0; i < job->reads.size(); ++i) {
            const Readback &read = job->reads[i];
            void *data = nullptr;
            auto texture = std::make_shared<Xr::ViewShot::Texture>();
            if (vkMapMemory(job->device, read.memory, 0, read.size, 0, &data) == VK_SUCCESS) {
                *texture = Xr::ViewShot::decodePixels(data, read.width, read.height, job->decodes[i]);
                vkUnmapMemory(job->device, read.memory);
            }
            textures.push_back(std::move(texture));
            freeLater([device = job->device, read] {
                vkFreeMemory(device, read.memory, nullptr);
                vkDestroyBuffer(device, read.buffer, nullptr);
            });
        }
        for (size_t i = 0; i < job->layers.size(); ++i) {
            job->layers[i].texture = textures[job->source[i]];
            const XrRect2Di &r = job->rects[i];
            const auto &whole = job->layers[i].texture;
            if (r.extent.width > 0 && r.extent.height > 0 && whole
                && (r.offset.x > 0 || r.offset.y > 0 || r.extent.width < whole->width || r.extent.height < whole->height)) {
                // Only the part of its image the layer shows (a cropped picture, a level's copy in the corner).
                auto part = std::make_shared<Xr::ViewShot::Texture>();
                const int x0 = std::clamp(r.offset.x, 0, whole->width - 1), y0 = std::clamp(r.offset.y, 0, whole->height - 1);
                part->width = std::min(r.extent.width, whole->width - x0);
                part->height = std::min(r.extent.height, whole->height - y0);
                part->rgba.resize(size_t(part->width) * part->height * 4);
                for (int y = 0; y < part->height; ++y) {
                    std::copy_n(whole->rgba.begin() + (size_t(y0 + y) * whole->width + x0) * 4, size_t(part->width) * 4,
                                part->rgba.begin() + size_t(y) * part->width * 4);
                }
                job->layers[i].texture = part;
            }
            // One eye's share of it (3D: the left eye's half).
            if (const std::array<float, 4> &share = job->parts[i]; share != std::array<float, 4>{0.0f, 0.0f, 1.0f, 1.0f} && job->layers[i].texture) {
                const auto &all = job->layers[i].texture;
                auto half = std::make_shared<Xr::ViewShot::Texture>();
                const int x0 = int(share[0] * all->width), y0 = int(share[1] * all->height);
                half->width = std::max(1, int(share[2] * all->width) - x0);
                half->height = std::max(1, int(share[3] * all->height) - y0);
                half->rgba.resize(size_t(half->width) * half->height * 4);
                for (int y = 0; y < half->height; ++y) {
                    std::copy_n(all->rgba.begin() + (size_t(y0 + y) * all->width + x0) * 4, size_t(half->width) * 4,
                                half->rgba.begin() + size_t(y) * half->width * 4);
                }
                job->layers[i].texture = half;
            }
        }
        const QImage picture = Xr::ViewShot::toSrgb8(Xr::ViewShot::render(job->camera, job->layers));
        const bool ok = picture.save(job->path);
        qCInfo(lcXr).noquote() << "screenshot:" << (ok ? "saved" : "could not save") << job->path << "from" << job->layers.size() << "layer(s)";
        if (ok) {
            screenshotSaved(job->path);
        }
    });
    for (int h = 0; h < 2; ++h) {
        input.haptic(h, 0.5f, 80'000'000);
    }
}

void XrCompositor::Impl::screenshotSaved(const QString &path)
{
    std::lock_guard lock(savedShot->mutex);
    savedShot->path = path;
}

void XrCompositor::Impl::logStats()
{
    const auto now = Clock::now();
    if (now - statsSince < std::chrono::seconds(10)) {
        return;
    }
    int filtered = 0;
    int enlarged = 0;
    // What the layers hold (browsers make and drop video surfaces all the time: these must come back down).
    int swapchains = 0;
    double swapchainMegabytes = 0.0; // the runtime's images, made for Rift Home
    double imageMegabytes = 0.0; // Rift Home's own: pass, filtered and shared-memory source images, staging
    for (const auto &[id, layer] : layers) {
        filtered += layer.hasImage && layer.level > 0;
        enlarged += layer.hasImage && layer.level == Spatial::Sharpness::kUpLevel;
        const auto megabytes = [](VkFormat format, int width, int height) {
            return (format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8.0 : 4.0) * width * height / 1e6;
        };
        if (layer.swapchain != XR_NULL_HANDLE) {
            ++swapchains;
            swapchainMegabytes += megabytes(layer.format, layer.swapWidth, layer.swapHeight) * double(layer.images.size());
        }
        imageMegabytes += layer.passImage != VK_NULL_HANDLE ? megabytes(layer.storage, layer.width, layer.height) : 0.0;
        imageMegabytes += layer.scaledImage != VK_NULL_HANDLE ? megabytes(layer.storage, layer.scaledWidth, layer.scaledHeight) : 0.0;
        imageMegabytes += layer.sourceImage != VK_NULL_HANDLE ? megabytes(layer.sourceFormat, layer.sourceWidth, layer.sourceHeight) : 0.0;
        imageMegabytes += double(layer.stagingSize) / 1e6;
    }
    qCInfo(lcXr).noquote() << QStringLiteral("10 s: %1 frames (%2/s), %3 layer(s), %4 copies, %5 waited for the client's GPU, %6 not shown%7%8%9")
                                  .arg(frames)
                                  .arg(frames / 10.0, 0, 'f', 1)
                                  .arg(lastLayerCount)
                                  .arg(copies)
                                  .arg(deferred)
                                  .arg(notShown)
                                  .arg(keysTyped ? QStringLiteral(", %1 key(s) typed").arg(keysTyped) : QString())
                                  .arg(skipped ? QStringLiteral(", %1 out of view (not copied)").arg(skipped) : QString())
                                  .arg(filtered || enlarged || rescaled
                                           ? QStringLiteral(", %1 shown filtered, %2 enlarged (%3 refiltered)").arg(filtered).arg(enlarged).arg(rescaled)
                                           : QString())
                           << QStringLiteral("| held: %1 layers, %2 swapchains (%3 MB) + %4 spare (%5 MB), images %6 MB, %7 client buffers imported")
                                  .arg(layers.size())
                                  .arg(swapchains)
                                  .arg(swapchainMegabytes, 0, 'f', 0)
                                  .arg(spareSwapchains.size())
                                  .arg(std::accumulate(spareSwapchains.begin(), spareSwapchains.end(), 0.0,
                                                       [](double sum, const SpareSwapchain &spare) { return sum + spare.megabytes(); }),
                                       0, 'f', 0)
                                  .arg(imageMegabytes, 0, 'f', 0)
                                  .arg(importCache.size());
    if (frames > 0) {
        const auto stage = [this](const StageTime &t) {
            return QStringLiteral("%1/%2").arg(t.sum / frames, 0, 'f', 2).arg(t.most, 0, 'f', 1);
        };
        qCInfo(lcXr).noquote() << QStringLiteral("10 s: frame work ms (mean/most) %1: copies %2 (GPU wait %3), controllers %4, xrEndFrame %5, rest %6; %7 frame(s) over 9 ms")
                                      .arg(stage(workTime), stage(copyTime), stage(copyWaitTime), stage(controllerTime), stage(endTime), stage(otherTime))
                                      .arg(slowFrames)
                               << (swapchainCount ? QStringLiteral("| %1 swapchain(s) made, %2 ms, most %3").arg(swapchainCount).arg(swapchainTime.sum, 0, 'f', 1).arg(swapchainTime.most, 0, 'f', 1)
                                                  : QString())
                               << (swapchainsReused ? QStringLiteral("| %1 reused").arg(swapchainsReused) : QString());
        const auto [offFrame, offFrameMs, offFrameMost] = importer ? importer->takeStats() : std::tuple<int, double, double>{};
        qCInfo(lcXr).noquote() << QStringLiteral("10 s: copies' parts ms (mean/most): layers destroyed %1, spare swapchains destroyed %2, swapchain image waits %3, dmabuf imports %4, recording %5 (imports in it), finishing %6")
                                      .arg(stage(destroyTime), stage(spareTime), stage(imageWaitTime), stage(importTime), stage(recordTime), stage(finishTime))
                               << (offFrame ? QStringLiteral("| %1 imported off the frame thread, %2 ms, most %3").arg(offFrame).arg(offFrameMs, 0, 'f', 1).arg(offFrameMost, 0, 'f', 1)
                                            : QString())
                               << (imagesMade ? QStringLiteral("| %1 image(s) made, %2 ms a frame at most").arg(imagesMade).arg(imageMakeTime.most, 0, 'f', 1) : QString())
                               << (imagesReused ? QStringLiteral("| %1 spare image(s) taken").arg(imagesReused) : QString())
                               << (shmPictures ? QStringLiteral("| %1 shm picture(s), %2 as their changed part: %3 MB sent of %4 MB")
                                                     .arg(shmPictures)
                                                     .arg(shmParts)
                                                     .arg(shmSentMegabytes, 0, 'f', 1)
                                                     .arg(shmWholeMegabytes, 0, 'f', 1)
                                               : QString());
        shmPictures = shmParts = imagesReused = 0;
        shmSentMegabytes = shmWholeMegabytes = 0.0;
        imagesMade = 0;
        imageMakeTime = StageTime{};
    }
    workTime = copyTime = copyWaitTime = controllerTime = endTime = otherTime = swapchainTime = StageTime{};
    destroyTime = imageWaitTime = importTime = recordTime = finishTime = spareTime = StageTime{};
    swapchainsReused = 0;
    swapchainCount = 0;
    slowFrames = 0;
    frames = copies = deferred = notShown = keysTyped = skipped = rescaled = 0;
    statsSince = now;
}

bool XrCompositor::Impl::actionHeld(int hand, Spatial::ButtonAction action, bool stickQuiet) const
{
    using Spatial::ControllerInput;
    using Spatial::inputBit;
    const Spatial::InputMask sticks = inputBit(ControllerInput::LeftStick) | inputBit(ControllerInput::RightStick);
    // The hand a binding belongs to: that of its buttons (grips do not say: they only join a chord).
    const Spatial::InputMask leftHand = inputBit(ControllerInput::LeftPrimary) | inputBit(ControllerInput::LeftSecondary)
        | inputBit(ControllerInput::LeftMenu) | inputBit(ControllerInput::LeftStick);
    const Spatial::InputMask rightHand = inputBit(ControllerInput::RightPrimary) | inputBit(ControllerInput::RightSecondary) | inputBit(ControllerInput::RightStick);
    for (const auto &[heldAction, binding] : bindingResult.heldBy) {
        const Spatial::InputMask mask = binding.mask();
        if (heldAction != action || !(mask & (hand == 0 ? leftHand : rightHand))) {
            continue;
        }
        if (!(mask & sticks) || stickQuiet) {
            return true; // a thumbstick's press counts unless the stick was just scrolling
        }
    }
    return false;
}

void XrCompositor::Impl::performAction(LayerBridge &bridge, Spatial::ButtonAction action)
{
    using Spatial::ButtonAction;
    switch (action) {
    case ButtonAction::Screenshot:
        screenshotPending = true;
        break;
    case ButtonAction::Keyboard:
        if (keyboardOpen) {
            closeKeyboard(bridge);
        } else {
            openKeyboard(false, Spatial::azimuthOf(head.forward()));
        }
        break;
    case ButtonAction::Recline:
        // Lying back, it needs no looking at the dock: the arrangement turns to where the user looks now.
        setRecline(!reclined, roomHead);
        break;
    case ButtonAction::FollowAll:
        performDock(bridge, 0, Spatial::DockItem::FollowAll);
        break;
    case ButtonAction::GameMode:
        performDock(bridge, 0, Spatial::DockItem::Gamepad);
        break;
    case ButtonAction::Settings:
        performDock(bridge, 0, Spatial::DockItem::Settings);
        break;
    case ButtonAction::Notifications:
        performDock(bridge, 0, Spatial::DockItem::Notifications);
        break;
    case ButtonAction::VolumeUp:
        performDock(bridge, 0, Spatial::DockItem::VolumeUp);
        break;
    case ButtonAction::VolumeDown:
        performDock(bridge, 0, Spatial::DockItem::VolumeDown);
        break;
    case ButtonAction::Mute:
        performDock(bridge, 0, Spatial::DockItem::Volume);
        break;
    case ButtonAction::LiveView:
        if (!liveViewSource.isEmpty()) {
            setLiveView(bridge, !liveView);
        }
        break;
    default:
        break; // Home and the dock have their own handling below (their toggles are rate limited); the clicks are held
    }
}

void XrCompositor::Impl::updateLensTest(XrTime displayTime)
{
    if (std::exchange(lensTestCommand, false) && lensTest == LensTest::Off) {
        lensTest = LensTest::Arming;
        lensTestUntil = Clock::now() + kLensTestLongest;
        lensDensity = 0.0f;
        lensSpacing = -1;
        // The cross pixel for pixel on the panel, as Oculus draws it, where the runtime can (RiftLinux on a CV1): drawn
        // here, it reaches the panel through two resamplings, its lines farther apart.
        lensRuntimeCross = runtimeApps && runtimeApps->canDrawLensPattern();
        if (lensRuntimeCross) {
            runtimeApps->setLensPattern(true);
        }
        qCInfo(lcXr).noquote() << "lens test: shown until a button is pressed, the cross drawn by"
                               << (lensRuntimeCross ? QStringLiteral("the runtime") : QStringLiteral("Rift Home"));
    }
    lensEyesValid = false;
    if (lensTest == LensTest::Off) {
        return;
    }
    if (lensRuntimeCross && !runtimeApps->canDrawLensPattern()) {
        lensRuntimeCross = false; // it refused: drawn here after all
        lensSpacing = -1;
    }
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locate.displayTime = displayTime;
    locate.space = viewSpace;
    XrViewState viewState{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t located = 0;
    const XrViewStateFlags needed = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    if (XR_FAILED(xrLocateViews(session, &locate, &viewState, 2, &located, views)) || located != 2 || (viewState.viewStateFlags & needed) != needed) {
        return;
    }
    for (int eye = 0; eye < 2; ++eye) {
        lensEyes[eye] = toPose(views[eye].pose);
    }
    lensEyesValid = true;
    if (lensDensity <= 0.0f) {
        // The runtime's 1:1 size at the lens centre (as for sharpness at a distance): the recommended width over the
        // views' tangent width. A line a pixel wide in the picture is then a pixel of the panel there.
        float tangents = 0.0f;
        for (const XrView &view : views) {
            tangents += (std::tan(view.fov.angleRight) - std::tan(view.fov.angleLeft)) / 2.0f;
        }
        lensDensity = eyeWidth > 0 && tangents > 0.1f ? float(eyeWidth) / tangents : 800.0f;
    }
    // The lens spacing: how far apart the runtime puts the eyes, which follows the CV1's lens slider (RiftLinux: the
    // slider's reading, or the distance set by hand). Painted again when it moves by a millimetre (not on a reading
    // that flickers at a half).
    const float spacing = (lensEyes[1].position - lensEyes[0].position).length() * 1000.0f;
    if (lensSpacing < 0 || std::fabs(spacing - float(lensSpacing)) > 0.7f) {
        lensSpacing = int(std::lround(spacing));
        paintArt(kLensTestLayer, &FrameArt::lensTest, lensDensity, lensSpacing, !lensRuntimeCross);
        qCInfo(lcXr).noquote() << QStringLiteral("lens test: lens spacing %1 mm (the panel's %2 px a radian)").arg(lensSpacing).arg(lensDensity, 0, 'f', 0);
    }
}

void XrCompositor::Impl::endLensTest(const char *why)
{
    lensTest = LensTest::Off;
    lensEyesValid = false;
    if (std::exchange(lensRuntimeCross, false)) {
        runtimeApps->setLensPattern(false);
    }
    cancelArt(kLensTestLayer);
    destroyLayer(kLensTestLayer);
    qCInfo(lcXr) << "lens test ended:" << why;
}

void XrCompositor::Impl::endRecording(const QString &binding)
{
    recordingBinding = false;
    bindingRecorder.reset();
    inputsQuiet = true; // what is still held does nothing
    qCInfo(lcXr).noquote() << "binding recorded:" << (binding.isEmpty() ? QStringLiteral("none") : binding);
    if (bindingRecorded) {
        bindingRecorded(binding);
    }
}

void XrCompositor::Impl::interact(LayerBridge &bridge, XrTime displayTime, float dt)
{
    const bool real = inputReady && focused && !options.deskView && input.sync(space, displayTime, hands);
    if (!real) {
        hands[0] = hands[1] = XrInput::Hand{};
    }
    for (int h = 0; h < 2; ++h) {
        if (hands[h].tracked) {
            // Smoothed in the room, then into the arrangement's space (recline): pointing meets the windows where they
            // are shown. The grip stays in the room: the controller is drawn where it is.
            hands[h].aim = recline.inverse() * rayFilters[h].filter(hands[h].aim, dt);
        } else {
            rayFilters[h].reset();
        }
    }
    const bool scripted = options.selfTest && selfTestHand(hands[1]);
    if (selfTestMenu) {
        performMenu(bridge, 1, selfTestWindow, *selfTestMenu);
        selfTestMenu.reset();
    }
    if (selfTestDock) {
        performDock(bridge, 1, *selfTestDock);
        selfTestDock.reset();
    }
    // Game mode: the controllers are a gamepad for the game; nothing else sees them, no rays.
    if (gameMode) {
        const XrInput::Hand &l = hands[0];
        const XrInput::Hand &r = hands[1];
        Spatial::GamepadState pad = Spatial::gamepadFrom({l.stickX, l.stickY, l.trigger, l.squeeze, l.dock, l.home, l.stickClick},
                                                          {r.stickX, r.stickY, r.trigger, r.squeeze, r.primary, r.secondary, r.stickClick});
        // The left menu button: a tap is Start; held a second it leaves game mode.
        const auto now = Clock::now();
        if (l.menu && !gameLeaving) {
            if (!gameMenuDownAt) {
                gameMenuDownAt = now;
                gameHoldHinted = false;
            } else if (!gameHoldHinted && now - *gameMenuDownAt > std::chrono::milliseconds(300)) {
                gameHoldHinted = true;
                showHint(QStringLiteral("Keep holding \u2630"), QStringLiteral("Game mode stops at one second."), 1);
            }
            if (gameMenuDownAt && now - *gameMenuDownAt > std::chrono::milliseconds(1000)) {
                gameLeaving = true;
                gameMenuDownAt.reset();
                setGameMode(bridge, false);
            }
        } else if (!l.menu) {
            if (gameMenuDownAt && now - *gameMenuDownAt < std::chrono::milliseconds(600)) {
                gameStartFrames = 6;
            }
            gameMenuDownAt.reset();
        }
        pad.start = gameStartFrames > 0;
        gameStartFrames = std::max(0, gameStartFrames - 1);
        if (gameMode) {
            gamepad.send(pad);
            for (int h = 0; h < 2; ++h) {
                hands[h] = XrInput::Hand{}; // no rays, no pointing, no dock or home buttons meanwhile
            }
        }
    }
    if (gameLeaving) {
        // The hold that left game mode: its button and the rest stay quiet until let go (home would open on it).
        if (!hands[0].menu) {
            gameLeaving = false;
        }
        hands[0].menu = false;
        hands[0].home = false;
    }
    // The lens test: any button ends it, once what was held when it opened is let go. Meanwhile the controllers point
    // at nothing and press nothing, and after it nothing until all is let go (the press that ended it would click on
    // what is behind: Settings).
    if (lensTest != LensTest::Off || lensTestQuiet) {
        bool held = false;
        for (const XrInput::Hand &in : hands) {
            held = held || in.trigger > 0.3f || in.squeeze > 0.3f || in.primary || in.secondary || in.dock || in.home || in.menu
                || in.stickClick;
        }
        if (lensTest == LensTest::Arming && !held) {
            lensTest = LensTest::Shown;
        } else if (lensTest == LensTest::Shown && held) {
            endLensTest("a button pressed");
            lensTestQuiet = true;
        } else if (lensTest != LensTest::Off && Clock::now() > lensTestUntil) {
            endLensTest("no button pressed in two minutes");
            lensTestQuiet = held;
        } else if (lensTest == LensTest::Off && !held) {
            lensTestQuiet = false;
        }
        for (XrInput::Hand &in : hands) {
            if (lensTest != LensTest::Off) {
                in.tracked = false; // no ray, nothing pointed at
            }
            in.trigger = in.squeeze = in.stickX = in.stickY = 0.0f;
            in.primary = in.secondary = in.dock = in.home = in.menu = in.stickClick = false;
        }
    }
    // The buttons as the user set them (Settings, Controllers; outside game mode, which zeroed them above). A grip is an
    // input only in a chord (alone it grabs, as ever); the triggers are not inputs (they click, and are how Settings is used).
    if (!effectiveReady || !(effectiveFrom == options.buttons)) {
        effectiveFrom = options.buttons;
        effectiveButtons = options.buttons.effective();
        effectiveReady = true;
    }
    {
        using Spatial::ControllerInput;
        for (int h = 0; h < 2; ++h) {
            gripDown[h] = hands[h].squeeze > (gripDown[h] ? 0.4f : 0.6f);
        }
        const bool inputs[Spatial::kControllerInputs] = {hands[0].dock, hands[0].home, hands[0].menu, hands[0].stickClick, gripDown[0],
                                                         hands[1].primary, hands[1].secondary, hands[1].stickClick, gripDown[1]};
        inputsDown = 0;
        for (std::size_t i = 0; i < Spatial::kControllerInputs; ++i) {
            if (inputs[i]) {
                inputsDown |= Spatial::inputBit(ControllerInput(i));
            }
        }
    }
    if (const int command = std::exchange(recordCommand, 0)) {
        if (command == 1 && !recordingBinding) {
            recordingBinding = true;
            recordingDeadline = Clock::now() + std::chrono::seconds(10);
            bindingRecorder.reset();
            qCInfo(lcXr) << "recording a binding: press a button, or two together";
        } else if (command == 2 && recordingBinding) {
            endRecording({});
        }
    }
    if (recordingBinding) {
        // No button does anything meanwhile; the trigger still clicks (Cancel is pressed with it).
        bindingTracker.reset();
        bindingResult = {};
        if (const auto binding = bindingRecorder.update(inputsDown)) {
            endRecording(binding->name());
        } else if (Clock::now() > recordingDeadline) {
            endRecording({});
        }
    } else {
        if (inputsQuiet) {
            inputsQuiet = inputsDown != 0;
            inputsDown = 0;
        }
        bindingResult = bindingTracker.update(effectiveButtons, inputsDown);
    }
    // A binding given the left click is the trigger pulled: everything that takes the trigger takes it.
    for (int h = 0; h < 2; ++h) {
        if (actionHeld(h, Spatial::ButtonAction::LeftClick, true)) {
            hands[h].trigger = 1.0f;
        }
    }
    for (std::size_t a = 0; a < Spatial::kButtonActions; ++a) {
        if (bindingResult.isPressed(Spatial::ButtonAction(a))) {
            performAction(bridge, Spatial::ButtonAction(a));
        }
    }
    // A screenshot written (on the screenshot pool): said in the room now, after the picture was taken.
    {
        QString saved;
        {
            std::lock_guard lock(savedShot->mutex);
            saved.swap(savedShot->path);
        }
        if (!saved.isEmpty()) {
            showHint(QStringLiteral("Screenshot saved"), QStringLiteral("%1 in Pictures/RiftHome/screenshots").arg(QFileInfo(saved).fileName()), 3);
        }
    }
    if (screenshotInFrames > 0 && --screenshotInFrames == 0) {
        screenshotPending = true;
    }
    // Rays out of the way while the controllers rest (Settings: hidden after so many seconds; they get
    // in the way of films). Hidden, a hand points at nothing (frames and players' controls fade as for a hand put down).
    // Moving it or any button brings its ray back. A trigger pull that wakes it clicks where it still points (the
    // right trigger sometimes did nothing: the hand had held still on what it meant to click); only a
    // controller picked up and pulled at once (moved too) only wakes it.
    for (int h = 0; h < 2; ++h) {
        HandRest &rest = handRest[h];
        if (!hands[h].tracked) {
            continue;
        }
        const auto now = Clock::now();
        const Spatial::Vec3 aimDirection = hands[h].aim.forward();
        const XrInput::Hand &in = hands[h];
        const bool moved = std::acos(std::clamp(aimDirection.dot(rest.direction), -1.0f, 1.0f)) > Spatial::radians(1.5f)
            || (in.aim.position - rest.position).length() > 0.015f;
        const bool pressed = in.trigger > 0.2f || in.squeeze > 0.2f || in.primary || in.stickClick || in.dock || in.home || in.menu
            || std::fabs(in.stickX) > 0.2f || std::fabs(in.stickY) > 0.2f;
        if (moved || pressed) {
            if (rest.hidden) {
                rest.swallowTrigger = in.trigger > 0.2f && moved;
                qCInfo(lcXr) << "pointer" << h << "shown again";
            }
            rest.hidden = false;
            rest.activeAt = now;
            rest.direction = aimDirection;
            rest.position = in.aim.position;
        }
        if (options.pointerHideSeconds > 0 && !(scripted && h == 1) && !rest.hidden
            && now - rest.activeAt > std::chrono::seconds(options.pointerHideSeconds)) {
            rest.hidden = true;
            qCInfo(lcXr) << "pointer" << h << "hidden (still for" << options.pointerHideSeconds << "s)";
        }
        if (rest.swallowTrigger) {
            if (hands[h].trigger < 0.05f) {
                rest.swallowTrigger = false;
            } else {
                hands[h].trigger = 0.0f;
            }
        }
        if (rest.hidden) {
            hands[h].tracked = false;
        }
    }
    const uint32_t timeMs = uint32_t(displayTime / 1000000);
    if (!real && !scripted) {
        if (pointerWindow) {
            bridge.sendInput({PointerEvent::Type::Leave});
            pointerWindow = pressedWindow = 0;
        }
        hits[0].reset();
        hits[1].reset();
        chromeHits[0].reset();
        chromeHits[1].reset();
        if (grabHand >= 0) {
            layout.endGrab();
            grabHand = -1;
            grabByTrigger = false;
        }
        if (chromeDrag) {
            layout.endDrag();
            chromeDrag.reset();
        }
        for (int h = 0; h < 2; ++h) {
            keyHits[h].reset();
            if (keyHeld[h] >= 0) {
                sendKeys(bridge, keyboard.release(keyHeld[h]));
                keyHeld[h] = -1;
            }
        }
        return;
    }

    // The hand whose trigger or grip went down last points (not while a click is held).
    for (int h = 0; h < 2; ++h) {
        const bool down = (hands[h].trigger > 0.6f && !handState[h].trigger) || (hands[h].squeeze > 0.6f && !handState[h].squeeze);
        if (down && pressedWindow == 0) {
            activeHand = h;
        }
    }
    for (int h = 0; h < 2; ++h) {
        hits[h].reset();
        chromeHits[h].reset();
        chromeUnder[h].reset();
        if (!hands[h].tracked) {
            continue;
        }
        const Spatial::Vec3 origin = hands[h].aim.position;
        const Spatial::Vec3 direction = hands[h].aim.forward();
        // A click keeps its window until released, even when the ray leaves it (a drag, a text selection); but a drag and
        // drop goes to whatever window the ray is on (the drop lands there).
        const bool clickHeld = h == activeHand && pressedWindow && !bridge.dragging();
        // Home open: the windows are faded out, out of reach; cinema: only its window, and Settings over it.
        hits[h] = clickHeld ? layout.projectOnto(pressedWindow, origin, direction) : layout.hitTest(origin, direction, layout.cinemaWindow());
        if (!clickHeld && layout.cinemaWindow() && settingsWindow()) {
            const auto onSettings = layout.hitTest(origin, direction, settingsWindow());
            if (onSettings && (!hits[h] || onSettings->distance < hits[h]->distance)) {
                hits[h] = onSettings;
            }
        }
        if (launcherOpen) {
            hits[h].reset();
            continue;
        }
        if (clickHeld) {
            continue;
        }
        chromeUnder[h] = chromeHitTest(origin, direction);
        if (chromeDrag && chromeDrag->hand == h) {
            // Dragging a frame control: the ray is on its window's plane, not on any app.
            hits[h].reset();
            if (const auto onPlane = layout.projectOnto(chromeDrag->windowId, origin, direction)) {
                chromeHits[h] = ChromeHit{chromeDrag->windowId, chromeDrag->control, onPlane->distance, onPlane->point, onPlane->localX, onPlane->localY};
            }
        } else if (chromeUnder[h] && grabHand != h && (!hits[h] || chromeUnder[h]->distance < hits[h]->distance)) {
            hits[h].reset(); // on a frame control, nearer than any app under the ray
            chromeHits[h] = chromeUnder[h];
        }
    }

    // The keyboard: solid, nearer than the windows behind it; a key held keeps its hand on the keyboard.
    for (int h = 0; h < 2; ++h) {
        keyHits[h].reset();
        const bool busy = (h == activeHand && pressedWindow) || grabHand == h || (chromeDrag && chromeDrag->hand == h);
        if (!keyboardOpen || !hands[h].tracked || busy || (launcherOpen && !homeSearching)) {
            continue;
        }
        if (keyboardGrab && keyboardGrab->hand == h) {
            // Moving it: the ray is on it, not on what is behind.
            keyHits[h] = KeyHit{-1, keyboardGrab->distance, hands[h].aim.position + hands[h].aim.forward() * keyboardGrab->distance, true};
            hits[h].reset();
            chromeHits[h].reset();
            chromeUnder[h].reset();
            continue;
        }
        const auto onKeyboard = keyboardHitTest(hands[h].aim.position, hands[h].aim.forward());
        if (!onKeyboard) {
            continue;
        }
        const float nearest = std::min(hits[h] ? hits[h]->distance : 1e9f, chromeHits[h] ? chromeHits[h]->distance : 1e9f);
        if (keyHeld[h] >= 0 || onKeyboard->distance < nearest) {
            keyHits[h] = onKeyboard;
            hits[h].reset();
            chromeHits[h].reset();
            chromeUnder[h].reset();
        }
    }

    // Home on the left menu button (and Y); solid too, the nearer of it and the rest takes the ray. The menu button's
    // presses are logged next to the session's state changes (they take no focus; the Rift panel on
    // the right Oculus button does, while it is open).
    const bool toggleReady = Clock::now() - lastToggle > std::chrono::milliseconds(400);
    if (hands[0].menu != lastMenu) {
        if (hands[0].menu) {
            menuPressedAt = Clock::now();
            qCInfo(lcXr) << "menu button: pressed (home; runtime time" << hands[0].menuChanged / 1000000 << "ms)";
        } else {
            qCInfo(lcXr) << "menu button: released after"
                         << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - menuPressedAt).count()
                         << "ms (runtime time" << hands[0].menuChanged / 1000000 << "ms)";
        }
    }
    const bool homePressed = bindingResult.isPressed(Spatial::ButtonAction::Home);
    if (homePressed && toggleReady) {
        lastToggle = Clock::now();
        if (liveView) {
            setLiveView(bridge, false); // Home leaves the live view (back to the room as it was)
        } else {
            openLauncher(!launcherOpen);
        }
    }
    lastMenu = hands[0].menu;
    for (int h = 0; h < 2; ++h) {
        cellHits[h].reset();
        const bool busy = (h == activeHand && pressedWindow) || grabHand == h || (chromeDrag && chromeDrag->hand == h) || keyHeld[h] >= 0;
        if (!launcherOpen || !hands[h].tracked || busy) {
            continue;
        }
        const auto onLauncher = launcherHitTest(hands[h].aim.position, hands[h].aim.forward());
        if (!onLauncher) {
            continue;
        }
        const float nearest = std::min({hits[h] ? hits[h]->distance : 1e9f, chromeHits[h] ? chromeHits[h]->distance : 1e9f,
                                        keyHits[h] ? keyHits[h]->distance : 1e9f});
        if (cellPressed[h] >= 0 || onLauncher->distance < nearest) {
            cellHits[h] = onLauncher;
            hits[h].reset();
            chromeHits[h].reset();
            chromeUnder[h].reset();
            keyHits[h].reset();
        }
    }

    // A drag and drop: a tap when it starts and when it drops (with the badge beside the cursor).
    if (bridge.dragging() != wasDragging) {
        wasDragging = bridge.dragging();
        input.haptic(activeHand, wasDragging ? 0.4f : 0.25f, wasDragging ? 20'000'000 : 12'000'000);
        qCInfo(lcXr) << (wasDragging ? "drag: carrying" : "drag: dropped");
    }
    // The dock: X shows and hides it; solid as the rest, the nearest takes the ray.
    if (bindingResult.isPressed(Spatial::ButtonAction::Dock) && Clock::now() - lastToggle > std::chrono::milliseconds(400)) {
        lastToggle = Clock::now();
        if (liveView) {
            setLiveView(bridge, false); // the dock's button leaves the live view
        } else {
            openDock(!dockOpen);
        }
    }
    for (int h = 0; h < 2; ++h) {
        dockHits[h].reset();
        const bool busy = (h == activeHand && pressedWindow) || grabHand == h || (chromeDrag && chromeDrag->hand == h) || keyHeld[h] >= 0
            || cellPressed[h] >= 0 || (keyboardGrab && keyboardGrab->hand == h);
        if (!dockOpen || !hands[h].tracked || busy) {
            continue;
        }
        if (dockGrab && dockGrab->hand == h) {
            // Moving it: the ray is on it, not on what is behind.
            dockHits[h] = DockHit{Spatial::DockItem::None, dockGrab->distance, hands[h].aim.position + hands[h].aim.forward() * dockGrab->distance, true};
            hits[h].reset();
            chromeHits[h].reset();
            chromeUnder[h].reset();
            keyHits[h].reset();
            cellHits[h].reset();
            continue;
        }
        const auto onDock = dockHitTest(hands[h].aim.position, hands[h].aim.forward());
        if (!onDock) {
            continue;
        }
        const float nearest = std::min({hits[h] ? hits[h]->distance : 1e9f, chromeHits[h] ? chromeHits[h]->distance : 1e9f,
                                        keyHits[h] ? keyHits[h]->distance : 1e9f, cellHits[h] ? cellHits[h]->distance : 1e9f});
        if (dockPressed[h] != Spatial::DockItem::None || onDock->distance < nearest) {
            dockHits[h] = onDock;
            hits[h].reset();
            chromeHits[h].reset();
            chromeUnder[h].reset();
            keyHits[h].reset();
            cellHits[h].reset();
        }
    }

    // Notifications: the card and the dock's list, solid as the rest, the nearest takes the ray.
    for (int h = 0; h < 2; ++h) {
        noteHits[h].reset();
        const bool busy = (h == activeHand && pressedWindow) || grabHand == h || (chromeDrag && chromeDrag->hand == h) || keyHeld[h] >= 0
            || cellPressed[h] >= 0 || (keyboardGrab && keyboardGrab->hand == h) || (dockGrab && dockGrab->hand == h)
            || dockPressed[h] != Spatial::DockItem::None;
        if (!hands[h].tracked || busy) {
            continue;
        }
        const auto onNote = noteHitTest(hands[h].aim.position, hands[h].aim.forward());
        if (!onNote) {
            continue;
        }
        const float nearest = std::min({hits[h] ? hits[h]->distance : 1e9f, chromeHits[h] ? chromeHits[h]->distance : 1e9f,
                                        keyHits[h] ? keyHits[h]->distance : 1e9f, cellHits[h] ? cellHits[h]->distance : 1e9f,
                                        dockHits[h] ? dockHits[h]->distance : 1e9f});
        if (notePressed[h] || onNote->distance < nearest) {
            noteHits[h] = onNote;
            hits[h].reset();
            chromeHits[h].reset();
            chromeUnder[h].reset();
            keyHits[h].reset();
            cellHits[h].reset();
            dockHits[h].reset();
        }
    }

    // The start of a trigger pull, remembered for the click (see HandState::armed).
    for (int h = 0; h < 2; ++h) {
        HandState &state = handState[h];
        const float value = hands[h].trigger;
        if (value > 0.1f && state.lastTrigger <= 0.1f && hits[h]) {
            state.armed = HandState::Armed{hits[h]->windowId, hits[h]->x, hits[h]->y, hands[h].aim.forward(), Clock::now()};
        } else if (value < 0.05f) {
            state.armed.reset();
        }
        state.lastTrigger = value;
    }

    // Grip: grab the window the ray is on (or whose frame it is on); while held the thumbstick moves it
    // nearer/farther and resizes it.
    for (int h = 0; h < 2; ++h) {
        HandState &state = handState[h];
        const int hover = hits[h] ? hits[h]->windowId : 0;
        if (hover && hover != state.hoverWindow) {
            input.haptic(h, 0.15f, 8'000'000);
        }
        state.hoverWindow = hover;
        const Spatial::FrameControl control = chromeHits[h] && !chromeDrag ? chromeHits[h]->control : Spatial::FrameControl::None;
        if (control != Spatial::FrameControl::None && control != hapticControl[h]) {
            input.haptic(h, 0.12f, 6'000'000);
        }
        hapticControl[h] = control;
        if (hands[h].squeeze > 0.6f && !state.squeeze) {
            state.squeeze = true;
            const int target = hits[h] ? hits[h]->windowId : chromeHits[h] ? chromeHits[h]->windowId : 0;
            const float distance = hits[h] ? hits[h]->distance : chromeHits[h] ? chromeHits[h]->distance : 0.0f;
            if (target && grabHand < 0 && !chromeDrag && layout.beginGrab(target, hands[h].aim, distance)) {
                grabHand = h;
                grabByTrigger = false;
                input.haptic(h, 0.5f, 25'000'000);
                qCInfo(lcXr) << "grabbed window" << target;
                grabbedLocked(target);
            }
        } else if (hands[h].squeeze < 0.4f && state.squeeze) {
            state.squeeze = false;
            if (grabHand == h && !grabByTrigger) {
                qCInfo(lcXr) << "let go of window" << layout.grabbedWindow();
                layout.endGrab();
                grabHand = -1;
            }
        }
    }

    // Trigger on a frame control: grab bar, scale handle and tilt bar drag while held; menu buttons act on release.
    for (int h = 0; h < 2; ++h) {
        const bool was = handState[h].trigger;
        const bool down = was ? hands[h].trigger > 0.4f : hands[h].trigger > 0.6f;
        if (down && !was && !chromeDrag && chromeHits[h]) {
            beginChromeDrag(h, *chromeHits[h]);
        } else if (!down && was && chromeDrag && chromeDrag->hand == h) {
            endChromeDrag(bridge, h);
        }
    }
    // Trigger on a dock item: it acts when released on it.
    for (int h = 0; h < 2; ++h) {
        const bool was = handState[h].trigger;
        const bool down = was ? hands[h].trigger > 0.4f : hands[h].trigger > 0.6f;
        if (down && !was && dockHits[h] && dockHits[h]->bar && !dockGrab) {
            beginDockGrab(h, false, *dockHits[h]);
        } else if (!down && was && dockGrab && dockGrab->hand == h && !dockGrab->byGrip) {
            endDockGrab();
        } else if (down && !was && dockHits[h] && dockHits[h]->item != Spatial::DockItem::None) {
            dockPressed[h] = dockHits[h]->item;
            input.haptic(h, 0.3f, 10'000'000);
        } else if (!down && was && dockPressed[h] != Spatial::DockItem::None) {
            if (dockHits[h] && dockHits[h]->item == dockPressed[h]) {
                performDock(bridge, h, dockPressed[h]);
            }
            dockPressed[h] = Spatial::DockItem::None;
        }
    }
    // Trigger on a notification: it acts when released on the same part.
    for (int h = 0; h < 2; ++h) {
        const bool was = handState[h].trigger;
        const bool down = was ? hands[h].trigger > 0.4f : hands[h].trigger > 0.6f;
        if (down && !was && noteHits[h] && noteHits[h]->hit.part != Spatial::NotificationHit::Part::None) {
            notePressed[h] = noteHits[h];
            input.haptic(h, 0.3f, 10'000'000);
        } else if (!down && was && notePressed[h]) {
            if (noteHits[h] && noteHits[h]->card == notePressed[h]->card && noteHits[h]->hit == notePressed[h]->hit) {
                performNote(bridge, *notePressed[h]);
            }
            notePressed[h].reset();
        }
    }

    if (launcherOpen) {
        ++homeFrames;
        homeFramesOnHome += cellHits[0] || cellHits[1];
        homeFramesOnApp += (cellHits[0] && cellHits[0]->cell >= 0) || (cellHits[1] && cellHits[1]->cell >= 0);
    }
    // Trigger on an app: it starts when released on the same app; the thumbstick flips pages.
    for (int h = 0; h < 2; ++h) {
        const bool was = handState[h].trigger;
        const bool down = was ? hands[h].trigger > 0.4f : hands[h].trigger > 0.6f;
        if (down && !was && cellHits[h] && cellHits[h]->cell >= 0) {
            cellPressed[h] = cellHits[h]->cell;
            input.haptic(h, 0.3f, 10'000'000);
        } else if (down && !was && cellHits[h] && cellHits[h]->search) {
            // The search field: the keyboard types into it (opened for it if it was closed).
            homeSearching = true;
            if (!keyboardOpen) {
                openKeyboard(false, Spatial::azimuthOf(head.forward()));
                keyboardForSearch = true;
            }
            input.haptic(h, 0.3f, 10'000'000);
            qCInfo(lcXr) << "home: search";
        } else if (down && !was && cellHits[h] && cellHits[h]->card >= 0) {
            cardPressed[h] = cellHits[h]->card;
            cardClosePressed[h] = cellHits[h]->close;
            input.haptic(h, 0.3f, 10'000'000);
        } else if (!down && was && cardPressed[h] >= 0) {
            // A running app: brought in front of the user (back from minimized), home closes; or closed.
            const int card = cardPressed[h];
            if (cellHits[h] && cellHits[h]->card == card && cellHits[h]->close == cardClosePressed[h] && card < int(runningWindows.size())
                && runningWindows[size_t(card)].vr) {
                // Another VR app: the runtime shows it; Rift Home waits until the user switches back (the Rift panel's
                // Switch application) or the app ends. It has no close button here (not Rift Home's to close).
                if (!cardClosePressed[h] && runtimeApps) {
                    runtimeApps->makePrimary(runningWindows[size_t(card)].vrApp);
                    qCInfo(lcXr).noquote() << "home: VR app" << runningWindows[size_t(card)].title
                                           << "brought in front (back to Rift Home: the Rift panel's Switch application)";
                    openLauncher(false);
                }
                input.haptic(h, 0.5f, 20'000'000);
            } else if (cellHits[h] && cellHits[h]->card == card && cellHits[h]->close == cardClosePressed[h] && card < int(runningWindows.size())) {
                const int windowId = runningWindows[size_t(card)].windowId;
                if (cardClosePressed[h]) {
                    PointerEvent e;
                    e.type = PointerEvent::Type::Close;
                    e.windowId = windowId;
                    bridge.sendInput(e);
                    qCInfo(lcXr) << "home: window" << windowId << "closed";
                } else {
                    layout.setMinimized(windowId, false);
                    makeMain(windowId, "brought in front from Home");
                    qCInfo(lcXr) << "home: window" << windowId << "brought in front";
                    openLauncher(false);
                }
                input.haptic(h, 0.5f, 20'000'000);
            }
            cardPressed[h] = -1;
        } else if (down && !was && launcherOpen && !keyHits[h]) {
            qCInfo(lcXr).noquote() << "home: trigger" << (cellHits[h] ? "on home, between apps" : "not on home");
        } else if (!down && was && cellPressed[h] >= 0) {
            const std::vector<int> shown = homeApps();
            const size_t slot = size_t(launcherPage * Spatial::LauncherGrid::kPerPage + cellPressed[h]);
            const int index = slot < shown.size() ? shown[slot] : int(options.apps.size());
            if (!(cellHits[h] && cellHits[h]->cell == cellPressed[h])) {
                qCInfo(lcXr) << "home: released off the app it was pressed on: nothing started";
            }
            if (cellHits[h] && cellHits[h]->cell == cellPressed[h] && index < int(options.apps.size())) {
                PointerEvent e;
                e.type = PointerEvent::Type::Launch;
                e.button = uint32_t(index);
                bridge.sendInput(e);
                qCInfo(lcXr).noquote() << "launcher: starting" << options.apps[size_t(index)].name;
                input.haptic(h, 0.5f, 20'000'000);
                openLauncher(false);
            }
            cellPressed[h] = -1;
        }
        const float sx = hands[h].stickX;
        if (cellHits[h] && std::fabs(sx) > 0.7f && std::fabs(lastStickX[h]) <= 0.7f) {
            const int pages = Spatial::LauncherGrid::pages(int(homeApps().size()));
            launcherPage = std::clamp(launcherPage + (sx > 0.0f ? 1 : -1), 0, pages - 1);
        }
        lastStickX[h] = sx;
    }

    // Trigger on a key: key down (the app repeats while held), up on release wherever the ray is then.
    for (int h = 0; h < 2; ++h) {
        const bool was = handState[h].trigger;
        const bool down = was ? hands[h].trigger > 0.4f : hands[h].trigger > 0.6f;
        if (down && !was && keyHits[h] && keyHits[h]->bar && !keyboardGrab) {
            beginKeyboardGrab(h, false, *keyHits[h]);
        } else if (!down && was && keyboardGrab && keyboardGrab->hand == h && !keyboardGrab->byGrip) {
            endKeyboardGrab();
        } else if (down && !was && keyHits[h] && keyHits[h]->key >= 0 && keyHeld[h] < 0) {
            keyHeld[h] = keyHits[h]->key;
            if (homeSearching) {
                const Spatial::KeyDef &def = keyboard.keys()[size_t(keyHeld[h])];
                const bool upper = keyboard.shift() || (def.letter && keyboard.capsLock());
                keyboard.press(keyHeld[h]); // the modifiers' state only: nothing goes to a window
                typeIntoSearch(bridge, keyHeld[h], upper);
            } else {
                sendKeys(bridge, keyboard.press(keyHeld[h]));
            }
            input.haptic(h, 0.3f, 10'000'000);
            ++keysTyped;
        } else if (!down && was && keyHeld[h] >= 0) {
            if (homeSearching) {
                keyboard.release(keyHeld[h]);
            } else {
                sendKeys(bridge, keyboard.release(keyHeld[h]));
            }
            keyHeld[h] = -1;
            if (keyboard.takeHide()) {
                homeSearching = false;
                keyboardForSearch = false;
                closeKeyboard(bridge);
            }
        }
    }
    for (int h = 0; h < 2; ++h) {
        const bool squeezed = hands[h].squeeze > 0.6f;
        if (squeezed && keyHits[h] && !keyboardGrab && grabHand < 0 && keyHeld[h] < 0) {
            beginKeyboardGrab(h, true, *keyHits[h]);
        } else if (hands[h].squeeze < 0.4f && keyboardGrab && keyboardGrab->hand == h && keyboardGrab->byGrip) {
            endKeyboardGrab();
        }
    }
    if (keyboardGrab) {
        updateKeyboardGrab(dt);
    }
    for (int h = 0; h < 2; ++h) {
        const bool squeezed = hands[h].squeeze > 0.6f;
        if (squeezed && dockHits[h] && !dockGrab && !keyboardGrab && grabHand < 0) {
            beginDockGrab(h, true, *dockHits[h]);
        } else if (hands[h].squeeze < 0.4f && dockGrab && dockGrab->hand == h && dockGrab->byGrip) {
            endDockGrab();
        }
    }
    if (dockGrab) {
        if (!dockOpen) {
            dockGrab.reset();
        } else {
            updateDockGrab(dt);
        }
    }
    if (chromeDrag) {
        const Spatial::Pose &aim = hands[chromeDrag->hand].aim;
        if (chromeDrag->control == Spatial::FrameControl::Scale) {
            layout.updateScale(aim.position, aim.forward());
        }
        // The resize handle: the app asked for the size under the ray, a few times a second (it lays itself out anew).
        if (chromeDrag->control == Spatial::FrameControl::Resize && resizeDrag && chromeHits[chromeDrag->hand]) {
            const auto [width, height] = resizeTarget(chromeDrag->windowId, *chromeHits[chromeDrag->hand]);
            const bool moved = std::abs(width - resizeDrag->width) > 6 || std::abs(height - resizeDrag->height) > 6;
            if (moved) {
                resizeDrag->pendingWidth = width;
                resizeDrag->pendingHeight = height;
                resizeDrag->moved = true; // a real drag: the release sends the last size
            }
            if (width > 0 && height > 0 && moved && Clock::now() - resizeDrag->sent > std::chrono::milliseconds(120)) {
                askResize(bridge, chromeDrag->windowId, width, height);
                resizeDrag->width = width;
                resizeDrag->height = height;
                resizeDrag->sent = Clock::now();
                resizeDrag->moved = true;
            }
        }
    }
    // The tilt bar: the thumbstick tilts (up/down) and turns (left/right) the window while the ray is on the bar or
    // the trigger holds it, steadily (dragging with the controller was too hard to control).
    for (int h = 0; h < 2; ++h) {
        const bool held = chromeDrag && chromeDrag->hand == h && chromeDrag->control == Spatial::FrameControl::Tilt;
        const bool hovered = !chromeDrag && chromeHits[h] && chromeHits[h]->control == Spatial::FrameControl::Tilt;
        if (!held && !hovered) {
            continue;
        }
        const int windowId = held ? chromeDrag->windowId : chromeHits[h]->windowId;
        constexpr float kRate = 0.87f; // radians a second at full deflection (50 degrees)
        layout.adjustTilt(windowId, deadzone(hands[h].stickY) * kRate * dt, deadzone(hands[h].stickX) * kRate * dt);
    }
    // The curvature slider: held, the knob follows the ray along the track (left flat, right bent;
    // it snaps to flat near the left end); on it or held, the thumbstick left/right bends it steadily.
    for (int h = 0; h < 2; ++h) {
        const bool held = chromeDrag && chromeDrag->hand == h && chromeDrag->control == Spatial::FrameControl::Curve;
        const bool hovered = !chromeDrag && chromeHits[h] && chromeHits[h]->control == Spatial::FrameControl::Curve;
        if (!held && !hovered) {
            continue;
        }
        const int windowId = held ? chromeDrag->windowId : chromeHits[h]->windowId;
        const auto placed = layout.windows().find(windowId);
        const auto framed = chrome.find(windowId);
        if (placed == layout.windows().end() || framed == chrome.end()) {
            continue;
        }
        const float before = placed->second.curvature;
        const float stick = deadzone(hands[h].stickX);
        if (stick != 0.0f) {
            constexpr float kRate = 0.6f; // flat to fully bent in under 2 s at full deflection
            layout.adjustCurvature(windowId, stick * kRate * dt);
        } else if (held && chromeHits[h]) {
            layout.setCurvature(windowId, framed->second.frame.curvatureAt(chromeHits[h]->localX));
        }
        const float after = layout.windows().at(windowId).curvature;
        if ((before == 0.0f) != (after == 0.0f)) {
            input.haptic(h, 0.3f, 10'000'000); // a tick into and out of flat
        }
    }
    if (grabHand >= 0) {
        const XrInput::Hand &holding = hands[grabHand];
        layout.updateGrab(holding.aim, head, deadzone(holding.stickY), deadzone(holding.stickX), dt);
    }

    // The Wayland pointer follows the active hand, unless that hand holds a window.
    const int a = activeHand;
    const XrInput::Hand &hand = hands[a];
    HandState &state = handState[a];
    const std::optional<Spatial::Hit> &hit = hits[a];
    const bool pointing = hit && grabHand != a;
    const bool trigger = state.trigger ? hand.trigger > 0.4f : hand.trigger > 0.6f;
    double px = lastX;
    double py = lastY;
    if (pointing) {
        if (trigger && !state.trigger) {
            // The click goes where the ray was when the pull began, if that was on this window, lately and close by.
            const auto &armed = state.armed;
            const bool rewind = armed && armed->windowId == hit->windowId && Clock::now() - armed->at < std::chrono::milliseconds(600)
                && std::acos(std::clamp(armed->direction.dot(hand.aim.forward()), -1.0f, 1.0f)) < Spatial::radians(4.0f);
            double cx = rewind ? armed->x : hit->x;
            double cy = rewind ? armed->y : hit->y;
            const Spatial::Vec3 aimed = rewind ? armed->direction : hand.aim.forward();
            if (lastPress && lastPress->windowId == hit->windowId && Clock::now() - lastPress->at < std::chrono::milliseconds(800)
                && std::acos(std::clamp(lastPress->direction.dot(aimed), -1.0f, 1.0f)) < Spatial::radians(1.5f)) {
                cx = lastPress->x; // the second click of a double click
                cy = lastPress->y;
                const uint32_t now = timeMs - clickTimeShiftMs;
                const uint32_t target = std::max(lastPressMs + 250u, lastReleaseMs + 30u);
                if (now > target && now - target < 2000u) {
                    clickTimeShiftMs += now - target;
                }
            }
            clickLock.press(cx, cy, aimed);
            lastPress = LastPress{hit->windowId, cx, cy, aimed, Clock::now()};
            lastPressMs = timeMs - clickTimeShiftMs;
        }
        std::tie(px, py) = clickLock.filter(hit->x, hit->y, hand.aim.forward(), dt);
        // Between the clicks of a double click the pointer stays where the first went, while the ray stays near it (a
        // second press there is snapped and stamped earlier, so no motion may come between them).
        if (!trigger && lastPress && lastPress->windowId == hit->windowId && Clock::now() - lastPress->at < std::chrono::milliseconds(800)
            && std::acos(std::clamp(lastPress->direction.dot(hand.aim.forward()), -1.0f, 1.0f)) < Spatial::radians(1.5f)) {
            px = lastPress->x;
            py = lastPress->y;
        }
    }
    const auto event = [&](PointerEvent::Type type) {
        PointerEvent e;
        e.type = type;
        e.windowId = hit ? hit->windowId : pointerWindow;
        e.x = px;
        e.y = py;
        e.timeMs = timeMs - clickTimeShiftMs;
        return e;
    };
    if (pointing) {
        if (hit->windowId != pointerWindow || std::fabs(px - lastX) > 0.25 || std::fabs(py - lastY) > 0.25) {
            bridge.sendInput(event(PointerEvent::Type::Motion));
            pointerWindow = hit->windowId;
            lastX = px;
            lastY = py;
        }
        const auto button = [&](uint32_t code, bool pressed) {
            PointerEvent e = event(PointerEvent::Type::Button);
            e.button = code;
            e.pressed = pressed;
            bridge.sendInput(e);
        };
        if (trigger != state.trigger) {
            button(BTN_LEFT, trigger);
            pressedWindow = trigger ? hit->windowId : 0;
            if (trigger) {
                lastClickedWindow = hit->windowId;
            }
            if (trigger) {
                input.haptic(a, 0.35f, 12'000'000);
            } else {
                clickLock.release();
                lastReleaseMs = timeMs - clickTimeShiftMs;
            }
        }
        // Right and middle click: the buttons given them (by default A and the thumbstick presses), a thumbstick's unless
        // the stick was just scrolling (a push that ends in a click).
        const bool stickQuiet = Clock::now() - state.lastDeflect > std::chrono::milliseconds(300);
        const bool right = actionHeld(a, Spatial::ButtonAction::RightClick, state.rightClick || stickQuiet);
        if (right != state.rightClick) {
            button(BTN_RIGHT, right);
            state.rightClick = right;
        }
        const bool middle = actionHeld(a, Spatial::ButtonAction::MiddleClick, state.middleClick || stickQuiet);
        if (middle != state.middleClick) {
            button(BTN_MIDDLE, middle);
            state.middleClick = middle;
        }
        const float sx = deadzone(hand.stickX);
        const float sy = deadzone(hand.stickY);
        if (sx != 0.0f || sy != 0.0f) {
            PointerEvent e = event(PointerEvent::Type::Axis);
            e.axisX = sx * 900.0 * dt; // surface pixels a second at full tilt
            e.axisY = -sy * 900.0 * dt; // stick forward scrolls up
            bridge.sendInput(e);
            state.scrolling = true;
        } else if (state.scrolling) {
            bridge.sendInput(event(PointerEvent::Type::AxisStop));
            state.scrolling = false;
        }
    } else if (pointerWindow && !(bridge.dragging() && trigger)) { // a drag crossing the gap between windows goes on
        if (state.trigger) {
            PointerEvent e = event(PointerEvent::Type::Button);
            e.button = BTN_LEFT;
            e.pressed = false;
            bridge.sendInput(e);
            clickLock.release();
        }
        if (state.rightClick) {
            PointerEvent e = event(PointerEvent::Type::Button);
            e.button = BTN_RIGHT;
            e.pressed = false;
            bridge.sendInput(e);
            state.rightClick = false;
        }
        if (state.middleClick) {
            PointerEvent e = event(PointerEvent::Type::Button);
            e.button = BTN_MIDDLE;
            e.pressed = false;
            bridge.sendInput(e);
            state.middleClick = false;
        }
        bridge.sendInput({PointerEvent::Type::Leave});
        pointerWindow = pressedWindow = 0;
    }
    for (int h = 0; h < 2; ++h) {
        HandState &st = handState[h];
        st.trigger = st.trigger ? hands[h].trigger > 0.4f : hands[h].trigger > 0.6f;
        st.primary = hands[h].primary;
        st.stickClick = hands[h].stickClick;
        if (std::fabs(hands[h].stickX) > 0.15f || std::fabs(hands[h].stickY) > 0.15f) {
            st.lastDeflect = Clock::now();
        }
    }
}

void XrCompositor::Impl::layoutChrome()
{
    // Windows gone: their frames' layers too.
    for (auto it = chrome.begin(); it != chrome.end();) {
        if (layout.windows().contains(it->first)) {
            ++it;
            continue;
        }
        for (int part = 0; part < kChromeParts; ++part) {
            destroyLayer(chromeLayer(it->first, part));
            pendingArt.erase(chromeLayer(it->first, part));
            cancelArt(chromeLayer(it->first, part));
        }
        if (chromeDrag && chromeDrag->windowId == it->first) {
            chromeDrag.reset();
        }
        it = chrome.erase(it);
    }
    for (const auto &[id, window] : layout.windows()) {
        Chrome &c = chrome[id];
        c.surface = layout.surfacePose(window);
        const float cornerRadius = options.cornerRadius / layout.pixelsPerMeter() * window.scale;
        c.frame = Spatial::FrameLayout::compute(layout.widthMeters(window), layout.heightMeters(window), cornerRadius,
                                                (c.surface.position - head.position).length());
        if (id == layout.cinemaWindow() && shapesFor(window)) {
            c.frame.showAspects();
        }
    }
}

std::optional<XrCompositor::Impl::ChromeHit> XrCompositor::Impl::chromeHitTest(Spatial::Vec3 origin, Spatial::Vec3 direction)
{
    // Where the ray meets each window's plane near it. Solid things (a window's content, a frame control) hide what is
    // behind them: a frame further away neither shows nor takes the ray (back windows' frames
    // showed through the front ones).
    struct Candidate {
        int windowId;
        float distance;
        Spatial::Vec3 point;
        float localX;
        float localY;
        Spatial::FrameControl control;
        bool nearEdge;
    };
    std::vector<Candidate> candidates;
    float solid = std::numeric_limits<float>::max();
    for (const auto &[id, c] : chrome) {
        if (layout.cinemaWindow() && !shownInCinema(id)) {
            continue;
        }
        if (const auto placed = layout.windows().find(id); placed != layout.windows().end() && placed->second.minimized) {
            continue;
        }
        const auto onPlane = layout.projectOnto(id, origin, direction); // its plane, or its curve
        if (!onPlane) {
            continue;
        }
        const float x = onPlane->localX;
        const float y = onPlane->localY;
        if (!c.frame.near(x, y)) {
            continue;
        }
        Spatial::FrameControl control = c.frame.hit(x, y);
        if (!cylinderLayers && (control == Spatial::FrameControl::Curve || control == Spatial::FrameControl::ResetCurve)) {
            control = Spatial::FrameControl::None; // no curved windows without cylinder layers (the slider is not drawn)
        }
        if (control == Spatial::FrameControl::Resize && layout.windows().contains(id) && !resizable(layout.windows().at(id))) {
            control = Spatial::FrameControl::None; // a fullscreen window's pixels are the screen's (the button is not drawn)
        }
        const bool inside = std::fabs(x) <= c.frame.windowWidth / 2.0f && std::fabs(y) <= c.frame.windowHeight / 2.0f;
        if (inside || control != Spatial::FrameControl::None) {
            solid = std::min(solid, onPlane->distance);
        }
        candidates.push_back({id, onPlane->distance, onPlane->point, x, y, control, c.frame.nearEdge(x, y)});
    }
    std::optional<ChromeHit> best;
    const auto now = Clock::now();
    for (const Candidate &k : candidates) {
        if (k.distance > solid + 1e-4f) {
            continue; // behind a window or a control
        }
        if (k.nearEdge) {
            chrome.at(k.windowId).lastNear = now; // the frame shows while the ray is near the window's edges
        }
        if (k.control != Spatial::FrameControl::None && (!best || k.distance < best->distance)) {
            best = ChromeHit{k.windowId, k.control, k.distance, k.point, k.localX, k.localY};
        }
    }
    return best;
}

void XrCompositor::Impl::beginChromeDrag(int hand, const ChromeHit &hit)
{
    const Spatial::Pose &aim = hands[hand].aim;
    switch (hit.control) {
    case Spatial::FrameControl::Grab:
        if (grabHand >= 0 || !layout.beginGrab(hit.windowId, aim, hit.distance)) {
            return;
        }
        grabHand = hand;
        grabByTrigger = true;
        grabbedLocked(hit.windowId);
        break;
    case Spatial::FrameControl::Scale:
        if (!layout.beginScale(hit.windowId, aim.position, aim.forward())) {
            return;
        }
        break;
    case Spatial::FrameControl::Tilt:
        if (!layout.beginTilt(hit.windowId, aim.position, aim.forward())) {
            return;
        }
        break;
    case Spatial::FrameControl::Curve:
        break; // the knob follows the ray while held (interact)
    case Spatial::FrameControl::Resize:
        if (const auto placed = layout.windows().find(hit.windowId); placed != layout.windows().end()) {
            ResizeDrag drag;
            drag.width = drag.startWidth = placed->second.widthPx;
            drag.height = drag.startHeight = placed->second.heightPx;
            drag.startX = hit.localX;
            drag.startY = hit.localY;
            drag.sent = Clock::now();
            resizeDrag = drag;
        }
        break;
    default:
        break; // menu buttons act on release
    }
    chromeDrag = ChromeDrag{hand, hit.windowId, hit.control};
    input.haptic(hand, 0.35f, 12'000'000);
    qCInfo(lcXr) << "frame:" << controlName(hit.control) << "pressed on window" << hit.windowId;
}

void XrCompositor::Impl::endChromeDrag(LayerBridge &bridge, int hand)
{
    const ChromeDrag drag = *chromeDrag;
    chromeDrag.reset();
    const auto placed = layout.windows().find(drag.windowId);
    switch (drag.control) {
    case Spatial::FrameControl::Grab:
        if (grabHand == hand) {
            layout.endGrab();
            grabHand = -1;
            grabByTrigger = false;
        }
        qCInfo(lcXr) << "frame: let go of window" << drag.windowId;
        break;
    case Spatial::FrameControl::Resize:
        if (resizeDrag && resizeDrag->moved) {
            // The last size the drag asked for, if not sent yet (not the ray's place at release: the hand moves away).
            const int width = resizeDrag->pendingWidth;
            const int height = resizeDrag->pendingHeight;
            if (width > 0 && height > 0 && (width != resizeDrag->width || height != resizeDrag->height)) {
                askResize(bridge, drag.windowId, width, height);
                qCInfo(lcXr) << "frame: resize done on window" << drag.windowId << width << "x" << height;
            }
        }
        resizeDrag.reset();
        break;
    case Spatial::FrameControl::Curve:
        if (placed != layout.windows().end()) {
            qCInfo(lcXr).noquote() << "frame: curve done on window" << drag.windowId
                                   << QStringLiteral("(curvature %1, radius %2 m)")
                                          .arg(placed->second.curvature, 0, 'f', 2)
                                          .arg(layout.curveRadius(placed->second), 0, 'f', 2);
        }
        break;
    case Spatial::FrameControl::Scale:
    case Spatial::FrameControl::Tilt:
        layout.endDrag();
        if (placed != layout.windows().end()) {
            qCInfo(lcXr).noquote() << "frame:" << controlName(drag.control) << "done on window" << drag.windowId
                                   << QStringLiteral("(scale %1, tilt %2 degrees, turn %3 degrees)")
                                          .arg(placed->second.scale, 0, 'f', 2)
                                          .arg(placed->second.tilt * 180.0f / float(M_PI), 0, 'f', 1)
                                          .arg(placed->second.turn * 180.0f / float(M_PI), 0, 'f', 1);
        }
        break;
    default:
        // A button: acts when released on it, or just beside it (the trigger's release moves the ray too: a
        // reset dot was released 1-2 cm off).
        if ((chromeUnder[hand] && chromeUnder[hand]->windowId == drag.windowId && chromeUnder[hand]->control == drag.control)
            || releasedNear(hand, drag)) {
            performMenu(bridge, hand, drag.windowId, drag.control);
        } else {
            qCInfo(lcXr) << "frame:" << controlName(drag.control) << "released off the button: nothing done";
        }
        break;
    }
}

bool XrCompositor::Impl::releasedNear(int hand, const ChromeDrag &drag) const
{
    const auto framed = chrome.find(drag.windowId);
    const auto onPlane = layout.projectOnto(drag.windowId, hands[hand].aim.position, hands[hand].aim.forward());
    if (framed == chrome.end() || !onPlane) {
        return false;
    }
    const Spatial::FrameLayout &f = framed->second.frame;
    const Spatial::FrameRect *rect = drag.control == Spatial::FrameControl::ResetTilt ? &f.resetTilt
        : drag.control == Spatial::FrameControl::ResetCurve                          ? &f.resetCurve
        : drag.control == Spatial::FrameControl::Lock                                ? &f.lock
                                                                                     : nullptr;
    for (int i = 0; i < Spatial::menuButtons(f.with3d); ++i) {
        if (Spatial::menuControl(i, f.with3d) == drag.control) {
            rect = &f.buttons[i];
        }
    }
    if (const int row = Spatial::rowIndex(drag.control); row >= 0) {
        rect = row < Spatial::kAspects ? &f.aspects[row] : &f.colours[row - Spatial::kAspects];
    }
    if (!rect) {
        return false;
    }
    return std::hypot(onPlane->localX - rect->x, onPlane->localY - rect->y) < std::max(rect->width, rect->height) / 2.0f + 0.02f * f.unit;
}

void XrCompositor::Impl::makeMain(int windowId, const char *why)
{
    std::map<int, Spatial::Vec3> before;
    for (const auto &[id, window] : layout.windows()) {
        before[id] = window.pose.position;
    }
    layout.makeMain(windowId, head);
    const auto describe = [this](Spatial::Vec3 position) {
        const Spatial::Vec3 relative = position - head.position;
        return QStringLiteral("%1 degrees, %2 m").arg(Spatial::azimuthOf(relative) * 180.0f / float(M_PI), 0, 'f', 1).arg(std::hypot(relative.x, relative.z), 0, 'f', 2);
    };
    QStringList moved;
    for (const auto &[id, window] : layout.windows()) {
        const auto was = before.find(id);
        if (id != windowId && was != before.end() && (window.pose.position - was->second).length() > 0.01f) {
            moved << QStringLiteral("window %1 from %2 to %3").arg(id).arg(describe(was->second), describe(window.pose.position));
        }
    }
    const auto placed = layout.windows().find(windowId);
    qCInfo(lcXr).noquote() << QStringLiteral("window %1 in front (%2) at %3; %4").arg(windowId).arg(QLatin1String(why))
                                  .arg(placed == layout.windows().end() ? QStringLiteral("?") : describe(placed->second.pose.position),
                                       moved.isEmpty() ? QStringLiteral("nothing moved aside") : QStringLiteral("moved aside: ") + moved.join(QStringLiteral(", ")));
}

void XrCompositor::Impl::performMenu(LayerBridge &bridge, int hand, int windowId, Spatial::FrameControl control)
{
    const auto command = [&](PointerEvent::Type type) {
        PointerEvent e;
        e.type = type;
        e.windowId = windowId;
        bridge.sendInput(e);
    };
    switch (control) {
    case Spatial::FrameControl::Follow:
        qCInfo(lcXr) << "frame: follow" << (layout.toggleFollow(windowId, head) ? "on" : "off") << "for window" << windowId;
        break;
    case Spatial::FrameControl::Main:
        makeMain(windowId, "Make Main");
        qCInfo(lcXr) << "frame: window" << windowId << "made main";
        break;
    case Spatial::FrameControl::Pin:
        qCInfo(lcXr) << "frame: window" << windowId << (layout.togglePin(windowId) ? "pinned" : "unpinned");
        break;
    case Spatial::FrameControl::Size: {
        const auto [fullscreen, maximized] = sizeStates[windowId];
        command(fullscreen ? PointerEvent::Type::Restore : maximized ? PointerEvent::Type::Fullscreen : PointerEvent::Type::Maximize);
        qCInfo(lcXr) << "frame: window" << windowId << (fullscreen ? "back to normal size" : maximized ? "fullscreen" : "maximized");
        break;
    }
    case Spatial::FrameControl::Close:
        command(PointerEvent::Type::Close);
        qCInfo(lcXr) << "frame: close asked for window" << windowId;
        break;
    case Spatial::FrameControl::Cinema: {
        const auto sizeCommand = [&](int id, PointerEvent::Type type) {
            PointerEvent e;
            e.type = type;
            e.windowId = id;
            bridge.sendInput(e);
        };
        const auto restore = [&] {
            // The app back to the size it had (cinema made it fullscreen, so its controls hide).
            sizeCommand(cinemaBefore.windowId, cinemaBefore.fullscreen ? PointerEvent::Type::Fullscreen
                                               : cinemaBefore.maximized ? PointerEvent::Type::Maximize
                                                                        : PointerEvent::Type::Restore);
        };
        const int current = layout.cinemaWindow();
        if (current) {
            layout.leaveCinema();
            restore();
            qCInfo(lcXr) << "frame: window" << current << "leaves cinema mode";
        }
        if (current != windowId) {
            const auto [fullscreen, maximized] = sizeStates[windowId];
            cinemaBefore = {windowId, fullscreen, maximized};
            layout.enterCinema(windowId, head);
            command(PointerEvent::Type::Fullscreen);
            qCInfo(lcXr) << "frame: window" << windowId << "in cinema mode (the others hidden, the room dimmed)";
            // mpv: the screen at its film's own shape from the start (no black bars), the film's own pixels.
            cinemaShape(bridge, hand, windowId, 0, true);
        }
        break;
    }
    case Spatial::FrameControl::ResetTilt:
        layout.resetTilt(windowId);
        qCInfo(lcXr) << "frame: window" << windowId << "back upright (tilt and turn reset)";
        break;
    case Spatial::FrameControl::ResetCurve:
        layout.setCurvature(windowId, 0.0f);
        qCInfo(lcXr) << "frame: window" << windowId << "flat again";
        break;
    case Spatial::FrameControl::AspectOriginal:
    case Spatial::FrameControl::Aspect43:
    case Spatial::FrameControl::AspectImaxFilm:
    case Spatial::FrameControl::Aspect16x9:
    case Spatial::FrameControl::Aspect185:
    case Spatial::FrameControl::AspectImax:
    case Spatial::FrameControl::Aspect2:
    case Spatial::FrameControl::Aspect239:
        cinemaShape(bridge, hand, windowId, Spatial::aspectIndex(control));
        return; // its own buzz
    case Spatial::FrameControl::ColourOriginal:
    case Spatial::FrameControl::ColourVibrant: {
        const auto placed = layout.windows().find(windowId);
        if (placed == layout.windows().end() || !shapesFor(placed->second)) {
            break;
        }
        const bool vibrant = control == Spatial::FrameControl::ColourVibrant;
        if (placed->second.vibrant != vibrant) {
            layout.setVibrant(windowId, vibrant);
            // Shown at once, also paused: its current picture again, in the new colours.
            PointerEvent e;
            e.type = PointerEvent::Type::Redraw;
            e.windowId = windowId;
            bridge.sendInput(e);
        }
        qCInfo(lcXr).noquote() << QStringLiteral("frame: window %1's film in %2 colours").arg(windowId).arg(vibrant ? "vibrant" : "its own");
        break;
    }
    case Spatial::FrameControl::Lock:
        if (layout.toggleLock(windowId)) {
            qCInfo(lcXr) << "frame: window" << windowId << "locked in place (a grab no longer moves it)";
            showHint(QStringLiteral("Window locked in place"), QStringLiteral("Grabbing it no longer moves it. Its size and scale still change."), 3);
        } else {
            qCInfo(lcXr) << "frame: window" << windowId << "unlocked";
            showHint(QStringLiteral("Window unlocked"), QStringLiteral("It moves when you grab it again."), 2);
        }
        break;
    case Spatial::FrameControl::Minimize:
        layout.setMinimized(windowId, true);
        qCInfo(lcXr) << "frame: window" << windowId << "minimized (Home's running apps bring it back)";
        break;
    case Spatial::FrameControl::Stereo: {
        const bool on = layout.toggleVideo3d(windowId);
        qCInfo(lcXr) << "frame: window" << windowId << "3D" << (on ? "on" : "off");
        if (on && !options.video3dReady && !options.video3dNeed.isEmpty()) {
            // What 2D video still lacks, and where to set it (a 3D film needs nothing).
            showHint(options.video3dNeed, options.video3dNeedHow + QStringLiteral(" 3D films need no setup."), 8);
        } else {
            showHint(on ? QStringLiteral("3D on") : QStringLiteral("3D off"),
                     on ? (options.video3dReady ? QStringLiteral("A 3D film is shown in 3D; other video is made 3D.")
                                                : QStringLiteral("A 3D film is shown in 3D. Other video needs the 3D setup first."))
                        : QStringLiteral("The window as it is, to both eyes."),
                     3);
        }
        break;
    }

    default:
        return;
    }
    input.haptic(hand, 0.5f, 20'000'000);
}

void XrCompositor::Impl::openKeyboard(bool automatic, float azimuth)
{
    // Below the gaze, an arm's length away (or where the user last moved it, relative to the gaze), turned to face the
    // eyes (as a laptop's keyboard is tilted up).
    const Spatial::Vec3 eye = head.position;
    const Spatial::Vec3 position = eye + Spatial::directionOf(azimuth + keyboardAzimuth) * keyboardDistance
        + Spatial::Vec3{0.0f, keyboardHeight, 0.0f};
    keyboardPose = {facingEye(position), position};
    keyboardOpen = true;
    keyboardAuto = automatic;
    qCInfo(lcXr) << "keyboard open" << (automatic ? "(a text field was focused)" : "(window menu)");
}

int XrCompositor::Impl::homeHovered() const
{
    for (int h : {activeHand, 1 - activeHand}) {
        const int cell = cellPressed[h] >= 0 ? cellPressed[h] : (cellHits[h] ? cellHits[h]->cell : -1);
        const std::vector<int> shown = homeApps();
        const size_t slot = size_t(launcherPage * Spatial::LauncherGrid::kPerPage + cell);
        if (cell >= 0 && slot < shown.size()) {
            return shown[slot];
        }
    }
    return -1;
}

void XrCompositor::Impl::openDock(bool open)
{
    if (open) {
        // Below the gaze (above where the keyboard opens), turned to face the eyes; "too much in the
        // face", so a little lower than first (was 26 cm below the eyes). Looking steeply up (lying back, not reclined),
        // "below the gaze" tilts up with the gaze: the dock opens in view, its Recline within reach.
        const bool steep = head.forward().y > std::sin(Spatial::radians(kDockTiltFromDegrees));
        const Spatial::Quat frame = steep ? Spatial::levelView(head).orientation : Spatial::Quat::fromYaw(-Spatial::azimuthOf(head.forward()));
        const Spatial::Vec3 position = head.position + frame.rotate(Spatial::directionOf(dockAzimuth) * dockDistance + Spatial::Vec3{0.0f, dockHeight, 0.0f});
        const Spatial::Vec3 z = (head.position - position).normalized();
        const Spatial::Vec3 x = frame.rotate({0.0f, 1.0f, 0.0f}).cross(z).normalized();
        dockPose = {Spatial::Quat::fromBasis(x, z.cross(x), z), position};
        // Where the user looked before looking down at the dock: what its Recline turns to.
        dockOpenedHead = roomHead;
    }
    for (int h = 0; h < 2; ++h) {
        dockHits[h].reset();
        dockPressed[h] = Spatial::DockItem::None;
    }
    dockOpen = open;
    if (!open) {
        notesOpen = false; // the list goes with the dock
    }
    qCInfo(lcXr) << (open ? "dock open" : "dock closed");
}

std::optional<XrCompositor::Impl::DockHit> XrCompositor::Impl::dockHitTest(Spatial::Vec3 origin, Spatial::Vec3 direction) const
{
    const Spatial::Vec3 normal = dockPose.orientation.rotate({0.0f, 0.0f, 1.0f});
    const float denom = direction.dot(normal);
    if (denom > -1e-4f) {
        return std::nullopt;
    }
    const float t = (dockPose.position - origin).dot(normal) / denom;
    if (t <= 0.0f) {
        return std::nullopt;
    }
    const Spatial::Vec3 point = origin + direction * t;
    const Spatial::Vec3 local = dockPose.inverse().transform(point);
    // Its grab bar under it (easy to hit: wider and taller than drawn).
    const float barY = -Spatial::DockLayout::height() / 2.0f - kDockBarGap;
    if (std::fabs(local.x) <= kDockBarWidth / 2.0f + 0.03f && std::fabs(local.y - barY) <= 0.022f) {
        return DockHit{Spatial::DockItem::None, t, point, true};
    }
    if (!Spatial::DockLayout::contains(local.x, local.y)) {
        return std::nullopt;
    }
    return DockHit{Spatial::DockLayout::itemAt(local.x, local.y), t, point};
}

void XrCompositor::Impl::setRecline(bool on, const Spatial::Pose &viewHead)
{
    reclined = on;
    reclineFrom = recline;
    reclineTarget = on ? Spatial::reclineTo(layout.home(), viewHead) : Spatial::Pose{};
    reclineProgress = 0.0f;
    if (on) {
        const Spatial::Vec3 view = viewHead.forward();
        const bool rolled = std::abs(Spatial::headRoll(viewHead)) >= Spatial::radians(Spatial::kReclineRollFollowDegrees);
        qCInfo(lcXr).noquote() << QStringLiteral("recline: the arrangement turns to the view (%1 degrees up%2)")
                                      .arg(std::asin(std::clamp(view.y, -1.0f, 1.0f)) * 180.0f / float(M_PI), 0, 'f', 0)
                                      .arg(rolled ? QStringLiteral(", turned with the head's roll") : QString());
    } else {
        qCInfo(lcXr) << "recline: upright again";
    }
}

void XrCompositor::Impl::setGameMode(LayerBridge &bridge, bool on)
{
    Q_UNUSED(bridge);
    if (on == gameMode) {
        return;
    }
    if (on) {
        if (!gamepad.open()) {
            return; // logged: no /dev/uinput, game mode stays off
        }
        gameMode = true;
        gameMenuDownAt.reset();
        gameStartFrames = 0;
        if (dockOpen) {
            openDock(false);
        }
        for (int h = 0; h < 2; ++h) {
            input.haptic(h, 0.5f, 60'000'000); // a firm tap: the controllers are a gamepad now
        }
        qCInfo(lcXr) << "game mode on: the controllers are a gamepad (hold the left menu button to stop)";
        showHint(QStringLiteral("Game mode: the controllers are a gamepad"),
                 QStringLiteral("To stop: hold the \u2630 button on the left controller for a second."), 8);
        return;
    }
    gamepad.rest(); // kept: the game keeps its pad for game mode's return
    gameMode = false;
    for (int h = 0; h < 2; ++h) {
        input.haptic(h, 0.3f, 30'000'000);
    }
    qCInfo(lcXr) << "game mode off: the controllers point again (the gamepad stays, nothing pressed)";
    showHint(QStringLiteral("Game mode off"), QStringLiteral("The controllers point again."), 3);
}

void XrCompositor::Impl::showHint(const QString &title, const QString &text, int seconds)
{
    // Where the user looks, a little below the middle (as a notification's card), facing the eyes.
    const Spatial::Vec3 forward = head.forward();
    const float pitch = std::clamp(std::asin(std::clamp(forward.y, -1.0f, 1.0f)) - kNoteCardBelowGaze, -1.2f, 0.8f);
    const Spatial::Vec3 direction = Spatial::directionOf(Spatial::azimuthOf(forward)) * std::cos(pitch) + Spatial::Vec3{0.0f, std::sin(pitch), 0.0f};
    const Spatial::Vec3 position = head.position + direction * kNoteCardDistance;
    hintPose = {facingEye(position), position};
    // Its whole text, wrapped (a notification's card cut it to one line).
    paintArt(kHintLayer, &FrameArt::hintCard, FrameArt::NotificationArt{QStringLiteral("Rift Home"), title, text, QImage(), false, {}}, 0,
             options.frameTheme);
    hintUntil = Clock::now() + std::chrono::seconds(seconds);
}

void XrCompositor::Impl::takeNotifications(LayerBridge &bridge)
{
    const uint64_t revision = bridge.notificationRevision();
    if (revision == noteRevision) {
        return;
    }
    noteRevision = revision;
    uint32_t card = 0;
    notes = bridge.notifications(card);
    const uint32_t previous = noteCard;
    noteCard = card; // before noteCardShown() below asks about it
    if (card != 0 && card != previous) {
        // A new one: its card where the user looks, a little below the middle of the view, facing the eyes
        // (placed above the dock's place, it was out of view once the dock had been put low).
        const Spatial::Vec3 forward = head.forward();
        const float pitch = std::clamp(std::asin(std::clamp(forward.y, -1.0f, 1.0f)) - kNoteCardBelowGaze, -1.2f, 0.8f);
        const Spatial::Vec3 direction = Spatial::directionOf(Spatial::azimuthOf(forward)) * std::cos(pitch) + Spatial::Vec3{0.0f, std::sin(pitch), 0.0f};
        const Spatial::Vec3 position = head.position + direction * kNoteCardDistance;
        noteCardPose = {facingEye(position), position};
        if (noteCardShown()) {
            for (int h = 0; h < 2; ++h) {
                input.haptic(h, 0.2f, 15'000'000); // a light tap: something arrived
            }
        }
        qCInfo(lcXr) << "notification card" << card << (noteCardShown() ? "shown" : "not shown (cinema or the list is open)");
    }
    for (int h = 0; h < 2; ++h) {
        notePressed[h].reset(); // rows may have moved
    }
}

int XrCompositor::Impl::noteCardActions() const
{
    for (const Notification &n : notes) {
        if (n.id == noteCard) {
            return std::min(int(n.actions.size()), Spatial::NotificationLayout::kMaxActions);
        }
    }
    return 0;
}

std::vector<int> XrCompositor::Impl::noteListActions() const
{
    std::vector<int> actions;
    for (size_t i = 0; i < std::min(notes.size(), size_t(Spatial::NotificationLayout::kMaxRows)); ++i) {
        actions.push_back(std::min(int(notes[i].actions.size()), Spatial::NotificationLayout::kMaxActions));
    }
    return actions;
}

bool XrCompositor::Impl::noteCardShown() const
{
    // Not over a film (cinema), nor while the list shows it anyway.
    if (noteCard == 0 || layout.cinemaWindow() || (dockOpen && notesOpen)) {
        return false;
    }
    return std::any_of(notes.begin(), notes.end(), [this](const Notification &n) {
        return n.id == noteCard;
    });
}

Spatial::Pose XrCompositor::Impl::noteListPose() const
{
    // Above the dock, over its bell (within the dock's width).
    using Spatial::NotificationLayout;
    const float half = std::max(0.0f, (Spatial::DockLayout::width() - NotificationLayout::listWidth()) / 2.0f);
    const float x = std::clamp(Spatial::DockLayout::rect(Spatial::DockItem::Notifications).x, -half, half);
    const float y = Spatial::DockLayout::height() / 2.0f + NotificationLayout::kGapAbove + NotificationLayout::listHeight(int(notes.size()), noteListActions()) / 2.0f;
    return {dockPose.orientation, dockPose.transform({x, y, 0.0f})};
}

std::optional<XrCompositor::Impl::NoteHit> XrCompositor::Impl::noteHitTest(Spatial::Vec3 origin, Spatial::Vec3 direction) const
{
    std::optional<NoteHit> best;
    const auto test = [&](const Spatial::Pose &pose, bool card) {
        const Spatial::Vec3 normal = pose.orientation.rotate({0.0f, 0.0f, 1.0f});
        const float denom = direction.dot(normal);
        if (denom > -1e-4f) {
            return;
        }
        const float t = (pose.position - origin).dot(normal) / denom;
        if (t <= 0.0f || (best && best->distance <= t)) {
            return;
        }
        const Spatial::Vec3 point = origin + direction * t;
        const Spatial::Vec3 local = pose.inverse().transform(point);
        const int count = int(notes.size());
        if (card) {
            const Spatial::NotificationHit hit = Spatial::NotificationLayout::cardHit(local.x, local.y, noteCardActions());
            if (hit.part != Spatial::NotificationHit::Part::None) {
                best = NoteHit{true, hit, t, point};
            }
        } else if (const std::vector<int> actions = noteListActions(); Spatial::NotificationLayout::listContains(local.x, local.y, count, actions)) {
            best = NoteHit{false, Spatial::NotificationLayout::listHit(local.x, local.y, count, actions), t, point}; // its glass takes the ray too
        }
    };
    if (noteCardShown()) {
        test(noteCardPose, true);
    }
    if (dockOpen && notesOpen) {
        test(noteListPose(), false);
    }
    return best;
}

void XrCompositor::Impl::performNote(LayerBridge &bridge, const NoteHit &hit)
{
    using Part = Spatial::NotificationHit::Part;
    uint32_t id = 0;
    if (hit.card) {
        id = noteCard;
    } else if (hit.hit.row >= 0 && size_t(hit.hit.row) < notes.size()) {
        id = notes[size_t(hit.hit.row)].id;
    }
    PointerEvent event;
    switch (hit.hit.part) {
    case Part::Card:
        event.type = PointerEvent::Type::NotificationActivate;
        break;
    case Part::Close:
        event.type = PointerEvent::Type::NotificationDismiss;
        break;
    case Part::ClearAll:
        event.type = PointerEvent::Type::NotificationDismiss;
        id = 0;
        break;
    case Part::Action:
        event.type = PointerEvent::Type::NotificationAction;
        event.index = hit.hit.action;
        break;
    case Part::None:
        return;
    }
    if (id == 0 && hit.hit.part != Part::ClearAll) {
        return;
    }
    event.button = id;
    bridge.sendInput(event);
    qCInfo(lcXr).noquote() << QStringLiteral("notification %1: %2")
                                  .arg(id)
                                  .arg(hit.hit.part == Part::Card       ? QStringLiteral("tapped")
                                           : hit.hit.part == Part::Close  ? QStringLiteral("closed")
                                           : hit.hit.part == Part::Action ? QStringLiteral("action button %1").arg(hit.hit.action)
                                                                          : QStringLiteral("all cleared"));
}

void XrCompositor::Impl::setLiveView(LayerBridge &bridge, bool on)
{
    if (on == liveView || (on && liveViewSource.isEmpty())) {
        return;
    }
    if (on) {
        // Nothing else drawn: Home, the keyboard, the dock and the notifications close; the windows and the room fade out.
        openLauncher(false);
        if (keyboardOpen) {
            closeKeyboard(bridge);
        }
        openDock(false);
        notesOpen = false;
        liveView = true;
        if (!liveRoom) {
            startLiveRoom();
        }
        liveViewStarting = Clock::now();
        showHint(QStringLiteral("Camera"), QStringLiteral("Starting\u2026"), 10);
        PointerEvent pause;
        pause.type = PointerEvent::Type::MediaPause;
        bridge.sendInput(pause);
        qCInfo(lcXr).noquote() << "live view: on," << liveViewSource;
    } else {
        liveView = false;
        liveViewStarting.reset();
        hintUntil.reset();
        stopLiveRoom();
        PointerEvent resume;
        resume.type = PointerEvent::Type::MediaResume;
        bridge.sendInput(resume);
        qCInfo(lcXr) << "live view: off";
    }
    input.haptic(activeHand, 0.3f, 15'000'000);
}

void XrCompositor::Impl::performDock(LayerBridge &bridge, int hand, Spatial::DockItem item)
{
    const auto command = [&](PointerEvent::Type type) {
        PointerEvent e;
        e.type = type;
        bridge.sendInput(e);
    };
    switch (item) {
    case Spatial::DockItem::Home:
        qCInfo(lcXr) << "dock: home";
        openLauncher(!launcherOpen);
        break;
    case Spatial::DockItem::Keyboard:
        // One keyboard, for the focused window (the one last clicked; its grab bar shows while typing).
        qCInfo(lcXr) << "dock: keyboard";
        if (keyboardOpen) {
            closeKeyboard(bridge);
        } else {
            openKeyboard(false, Spatial::azimuthOf(head.forward()));
        }
        break;
    case Spatial::DockItem::FollowAll: {
        const bool on = !layout.followAll();
        layout.setFollowAll(on, head);
        qCInfo(lcXr) << "dock: follow all" << (on ? "on" : "off");
        break;
    }
    case Spatial::DockItem::Settings: {
        // A toggle, as the dock's keyboard and home (it opened Settings but never closed it): open,
        // Settings closes; else it starts (new windows open in front). Home closes first: it fades the windows out
        // (Settings was once brought in front five times, unseen behind home).
        if (launcherOpen) {
            openLauncher(false);
        }
        const int window = settingsWindow();
        if (window) {
            PointerEvent e;
            e.type = PointerEvent::Type::Close;
            e.windowId = window;
            bridge.sendInput(e);
            qCInfo(lcXr) << "dock: settings closed";
        } else if (options.settingsApp >= 0) {
            PointerEvent e;
            e.type = PointerEvent::Type::Launch;
            e.button = uint32_t(options.settingsApp);
            bridge.sendInput(e);
            settingsToFront = true; // in front of the user when its window appears (new windows open beside the others)
            qCInfo(lcXr) << "dock: settings started";
        }
        break;
    }
    case Spatial::DockItem::Recline:
        // The dock was placed below the gaze before the turn: it closes, X shows it again below the new one.
        openDock(false);
        setRecline(!reclined, dockOpenedHead);
        break;
    case Spatial::DockItem::Gamepad:
        setGameMode(bridge, !gameMode);
        break;
    case Spatial::DockItem::LiveView:
        setLiveView(bridge, !liveView);
        break;
    case Spatial::DockItem::Screenshot:
        // The room without the dock in it: it closes, the picture is taken once it has faded (about a third of a second).
        openDock(false);
        screenshotInFrames = 30;
        qCInfo(lcXr) << "dock: screenshot";
        break;
    case Spatial::DockItem::Notifications:
        notesOpen = !notesOpen;
        noteListArt.reset();
        qCInfo(lcXr) << "dock: notifications" << (notesOpen ? "shown" : "hidden") << notes.size();
        break;
    case Spatial::DockItem::Network: {
        // Settings on its network page: the open window in front (and switched to that page), else Settings starts there.
        if (launcherOpen) {
            openLauncher(false);
        }
        if (const int window = settingsWindow()) {
            makeMain(window, "Settings in front (network)");
        }
        PointerEvent e;
        e.type = PointerEvent::Type::OpenSettings;
        e.button = 0;
        bridge.sendInput(e);
        qCInfo(lcXr) << "dock: network (Settings' network page)";
        break;
    }
    case Spatial::DockItem::VolumeDown:
        qCInfo(lcXr) << "dock: volume down";
        command(PointerEvent::Type::VolumeDown);
        break;
    case Spatial::DockItem::VolumeUp:
        qCInfo(lcXr) << "dock: volume up";
        command(PointerEvent::Type::VolumeUp);
        break;
    case Spatial::DockItem::Volume:
        qCInfo(lcXr) << "dock: mute on/off";
        command(PointerEvent::Type::MuteToggle);
        break;
    default:
        return;
    }
    input.haptic(hand, 0.45f, 18'000'000);
}

void XrCompositor::Impl::typeIntoSearch(LayerBridge &bridge, int key, bool upper)
{
    const Spatial::KeyDef &def = keyboard.keys()[size_t(key)];
    if (def.kind != Spatial::KeyDef::Kind::Key) {
        return; // Shift, Ctrl, Alt: their state only
    }
    switch (def.code) {
    case KEY_BACKSPACE:
        homeQuery.chop(1);
        break;
    case KEY_ESC:
        homeQuery.clear();
        break;
    case KEY_SPACE:
        homeQuery += QLatin1Char(' ');
        break;
    case KEY_ENTER: {
        // The first match starts.
        const std::vector<int> shown = homeApps();
        if (!shown.empty()) {
            PointerEvent e;
            e.type = PointerEvent::Type::Launch;
            e.button = uint32_t(shown.front());
            bridge.sendInput(e);
            qCInfo(lcXr).noquote() << "launcher: starting" << options.apps[size_t(shown.front())].name << "(search)";
            openLauncher(false);
        }
        return;
    }
    default:
        if (def.label.size() == 1) {
            homeQuery += upper ? (def.shiftLabel.isEmpty() ? def.label.toUpper() : def.shiftLabel) : def.label.toLower();
        }
        break;
    }
    launcherPage = 0;
}

void XrCompositor::Impl::openLauncher(bool open)
{
    if (!open) {
        // The search ends with home (and the keyboard it opened).
        homeQuery.clear();
        if (homeSearching && keyboardForSearch && keyboardOpen && bridgeForStatus) {
            closeKeyboard(*bridgeForStatus);
        }
        homeSearching = false;
        keyboardForSearch = false;
    }
    if (open) {
        // In front of where the user looks, a little nearer than the windows, facing them (the windows fade out).
        const float azimuth = Spatial::azimuthOf(head.forward());
        const Spatial::Vec3 position = head.position + Spatial::directionOf(azimuth) * 1.5f + Spatial::Vec3{0.0f, -0.05f, 0.0f};
        launcherPose = {Spatial::Quat::fromYaw(Spatial::facingYaw(position, head.position)), position};
    }
    for (int h = 0; h < 2; ++h) {
        cellHits[h].reset();
        cellPressed[h] = -1;
    }
    if (open && dockOpen) {
        openDock(false); // it would sit in front of home's lower rows and take the rays meant for them
    }
    if (open && !launcherOpen) {
        qCInfo(lcXr) << "home open";
    }
    if (!open && launcherOpen) {
        qCInfo(lcXr).noquote() << QStringLiteral("home closed after %1 frame(s): a ray on home in %2, on an app in %3")
                                      .arg(homeFrames)
                                      .arg(homeFramesOnHome)
                                      .arg(homeFramesOnApp);
    }
    homeFrames = homeFramesOnHome = homeFramesOnApp = 0;
    launcherOpen = open;
    if (open) {
        qCInfo(lcXr).noquote() << QStringLiteral("launcher open: %1 app(s)").arg(options.apps.size());
    }
}

std::optional<XrCompositor::Impl::CellHit> XrCompositor::Impl::launcherHitTest(Spatial::Vec3 origin, Spatial::Vec3 direction) const
{
    const Spatial::Vec3 normal = launcherPose.orientation.rotate({0.0f, 0.0f, 1.0f});
    const float denom = direction.dot(normal);
    if (denom > -1e-4f) {
        return std::nullopt;
    }
    const float t = (launcherPose.position - origin).dot(normal) / denom;
    if (t <= 0.0f) {
        return std::nullopt;
    }
    const Spatial::Vec3 point = origin + direction * t;
    const Spatial::Vec3 local = launcherPose.inverse().transform(point);
    if (!Spatial::LauncherGrid::contains(local.x, local.y)) {
        return std::nullopt;
    }
    int cell = Spatial::LauncherGrid::cellAt(local.x, local.y);
    if (cell >= 0 && launcherPage * Spatial::LauncherGrid::kPerPage + cell >= int(homeApps().size())) {
        cell = -1; // an empty cell on the last page
    }
    CellHit hit{cell, t, point};
    hit.search = Spatial::LauncherGrid::onSearch(local.x, local.y);
    if (cell < 0 && !hit.search) {
        hit.card = Spatial::LauncherGrid::cardAt(local.x, local.y, int(runningWindows.size()), hit.close);
    }
    return hit;
}

Spatial::Quat XrCompositor::Impl::facingEye(Spatial::Vec3 position) const
{
    const Spatial::Vec3 z = (head.position - position).normalized();
    const Spatial::Vec3 x = Spatial::Vec3{0.0f, 1.0f, 0.0f}.cross(z).normalized();
    return Spatial::Quat::fromBasis(x, z.cross(x), z);
}

void XrCompositor::Impl::beginKeyboardGrab(int hand, bool byGrip, const KeyHit &hit)
{
    keyboardGrab = KeyboardGrab{hand, byGrip, hit.distance,
                                keyboardPose.orientation.conjugate().rotate(keyboardPose.position - hit.point)};
    input.haptic(hand, 0.4f, 20'000'000);
}

void XrCompositor::Impl::updateKeyboardGrab(float dt)
{
    const XrInput::Hand &hand = hands[keyboardGrab->hand];
    // The grabbed point stays on the ray; the thumbstick pulls it nearer or pushes it away; it keeps facing the eyes.
    keyboardGrab->distance = std::clamp(keyboardGrab->distance * std::exp(deadzone(hand.stickY) * 1.2f * dt), 0.3f, 2.0f);
    const Spatial::Vec3 target = hand.aim.position + hand.aim.forward() * keyboardGrab->distance;
    Spatial::Vec3 position = target;
    for (int i = 0; i < 3; ++i) {
        position = target + facingEye(position).rotate(keyboardGrab->offsetLocal);
    }
    keyboardPose = {facingEye(position), position};
}

void XrCompositor::Impl::endKeyboardGrab()
{
    // Remembered relative to the gaze: it opens there next time.
    const Spatial::Vec3 relative = keyboardPose.position - head.position;
    keyboardAzimuth = Spatial::angleDifference(Spatial::azimuthOf(relative), Spatial::azimuthOf(head.forward()));
    keyboardDistance = std::max(0.3f, std::sqrt(relative.x * relative.x + relative.z * relative.z));
    keyboardHeight = relative.y;
    keyboardGrab.reset();
    savePending = true; // kept with the placements
    qCInfo(lcXr).noquote() << QStringLiteral("keyboard moved: %1 m away, %2 m below the eyes")
                                  .arg(keyboardDistance, 0, 'f', 2)
                                  .arg(-keyboardHeight, 0, 'f', 2);
}

void XrCompositor::Impl::beginDockGrab(int hand, bool byGrip, const DockHit &hit)
{
    dockGrab = DockGrab{hand, byGrip, hit.distance, dockPose.orientation.conjugate().rotate(dockPose.position - hit.point)};
    input.haptic(hand, 0.4f, 20'000'000);
}

void XrCompositor::Impl::updateDockGrab(float dt)
{
    const XrInput::Hand &hand = hands[dockGrab->hand];
    // As the keyboard: the grabbed point stays on the ray, the thumbstick nearer/farther, facing the eyes.
    dockGrab->distance = std::clamp(dockGrab->distance * std::exp(deadzone(hand.stickY) * 1.2f * dt), kDockMinDistance, kDockMaxDistance);
    const Spatial::Vec3 target = hand.aim.position + hand.aim.forward() * dockGrab->distance;
    Spatial::Vec3 position = target;
    for (int i = 0; i < 3; ++i) {
        position = target + facingEye(position).rotate(dockGrab->offsetLocal);
    }
    // Kept within reach: its distance (horizontal), height and angle from the gaze within the dock's bounds.
    Spatial::Vec3 relative = position - head.position;
    const float gaze = Spatial::azimuthOf(head.forward());
    const float azimuth = gaze + std::clamp(Spatial::angleDifference(Spatial::azimuthOf(relative), gaze), -kDockMaxAzimuth, kDockMaxAzimuth);
    const float horizontal = std::clamp(std::sqrt(relative.x * relative.x + relative.z * relative.z), kDockMinDistance, kDockMaxDistance);
    position = head.position + Spatial::directionOf(azimuth) * horizontal + Spatial::Vec3{0.0f, std::clamp(relative.y, kDockLowest, kDockHighest), 0.0f};
    dockPose = {facingEye(position), position};
}

void XrCompositor::Impl::endDockGrab()
{
    const Spatial::Vec3 relative = dockPose.position - head.position;
    dockAzimuth = std::clamp(Spatial::angleDifference(Spatial::azimuthOf(relative), Spatial::azimuthOf(head.forward())), -kDockMaxAzimuth, kDockMaxAzimuth);
    dockDistance = std::clamp(std::sqrt(relative.x * relative.x + relative.z * relative.z), kDockMinDistance, kDockMaxDistance);
    dockHeight = std::clamp(relative.y, kDockLowest, kDockHighest);
    dockGrab.reset();
    savePending = true; // kept with the placements: it opens there next time, also after a restart
    qCInfo(lcXr).noquote() << QStringLiteral("dock moved: %1 m away, %2 m below the eyes").arg(dockDistance, 0, 'f', 2).arg(-dockHeight, 0, 'f', 2);
}

void XrCompositor::Impl::closeKeyboard(LayerBridge &bridge)
{
    keyboardGrab.reset();
    for (int h = 0; h < 2; ++h) {
        if (keyHeld[h] >= 0) {
            sendKeys(bridge, keyboard.release(keyHeld[h]));
            keyHeld[h] = -1;
        }
        keyHits[h].reset();
    }
    keyboardOpen = false;
    keyboardAuto = false;
    qCInfo(lcXr) << "keyboard closed";
}

std::optional<XrCompositor::Impl::KeyHit> XrCompositor::Impl::keyboardHitTest(Spatial::Vec3 origin, Spatial::Vec3 direction) const
{
    const Spatial::Vec3 normal = keyboardPose.orientation.rotate({0.0f, 0.0f, 1.0f});
    const float denom = direction.dot(normal);
    if (denom > -1e-4f) {
        return std::nullopt;
    }
    const float t = (keyboardPose.position - origin).dot(normal) / denom;
    if (t <= 0.0f) {
        return std::nullopt;
    }
    const Spatial::Vec3 point = origin + direction * t;
    const Spatial::Vec3 local = keyboardPose.inverse().transform(point);
    const float barY = -keyboard.height() / 2.0f - kKeyboardBarGap;
    if (std::fabs(local.x) <= kKeyboardBarWidth / 2.0f + 0.02f && std::fabs(local.y - barY) <= 0.025f) {
        return KeyHit{-1, t, point, true};
    }
    if (!keyboard.contains(local.x, local.y)) {
        return std::nullopt;
    }
    return KeyHit{keyboard.hit(local.x, local.y), t, point, false};
}

void XrCompositor::Impl::sendKeys(LayerBridge &bridge, const std::vector<Spatial::KeyEvent> &events)
{
    for (const Spatial::KeyEvent &k : events) {
        PointerEvent e;
        e.type = PointerEvent::Type::Key;
        e.button = k.code;
        e.pressed = k.pressed;
        bridge.sendInput(e);
    }
}

QStringList XrCompositor::Impl::statsFor(int windowId, const Chrome &c) const
{
    const auto placed = layout.windows().find(windowId);
    if (placed == layout.windows().end()) {
        return {};
    }
    int width = placed->second.widthPx;
    int height = placed->second.heightPx;
    const bool resizing = chromeDrag && chromeDrag->windowId == windowId && chromeDrag->control == Spatial::FrameControl::Resize
        && resizeDrag && resizeDrag->moved && resizeDrag->pendingWidth > 0;
    if (resizing) {
        width = resizeDrag->pendingWidth;
        height = resizeDrag->pendingHeight;
    }
    QStringList lines{QStringLiteral("%1 %2 \u00d7 %3 pixels \u00b7 %4")
                          .arg(resizing ? QStringLiteral("Window, to") : QStringLiteral("Window:"))
                          .arg(width)
                          .arg(height)
                          .arg(FrameArt::aspectRatio(width, height))};
    const auto layer = layers.find(c.mainSurface);
    if (layer != layers.end() && layer->second.hasImage) {
        const SurfaceLayer &l = layer->second;
        const bool hdr = l.hdr.transfer == Color::LayerTransfer::Pq;
        // The app's own picture's depth (its buffer), not the layer's: HDR goes to the runtime as 16-bit float.
        const Color::PixelKind kind = Graphics::pixelKind(l.drmFormat);
        const QString depth = l.drmFormat == DRM_FORMAT_P010    ? QStringLiteral("10-bit YUV")
            : l.drmFormat == DRM_FORMAT_NV12    ? QStringLiteral("8-bit YUV")
            : kind == Color::PixelKind::Unorm10 ? QStringLiteral("10-bit")
            : kind == Color::PixelKind::Float16 ? QStringLiteral("16-bit float")
                                                : QStringLiteral("8-bit");
        lines << (hdr ? QStringLiteral("HDR (PQ, %1), %2").arg(Color::describe(l.hdr.primaries), depth) : QStringLiteral("SDR, %1").arg(depth));
        // What the runtime is handed for this window: all of it, or a copy made for its eye picture: averaged down
        // from more (supersampled), or enlarged with a sharp filter from fewer. Its size follows how much of the view
        // the window covers.
        lines << (l.level == 0 ? QStringLiteral("Sent to the runtime: all %1 \u00d7 %2").arg(l.width).arg(l.height)
                  : l.level == Spatial::Sharpness::kUpLevel
                  ? QStringLiteral("Sent to the runtime: %1 \u00d7 %2, enlarged").arg(l.shownWidth).arg(l.shownHeight)
                  : QStringLiteral("Sent to the runtime: %1 \u00d7 %2, averaged").arg(l.shownWidth).arg(l.shownHeight));
        // The runtime's output: each eye's picture of the whole view, Picture quality's percent of the CV1's panel.
        lines << QStringLiteral("Each eye's picture: %1 \u00d7 %2 (%3 %)")
                     .arg(int(std::lround(kPanelWidth * options.pictureQuality / 100.0)))
                     .arg(int(std::lround(kPanelHeight * options.pictureQuality / 100.0)))
                     .arg(options.pictureQuality);
    }
    return lines;
}

QString XrCompositor::Impl::labelFor(int windowId, Spatial::FrameControl control) const
{
    const auto placed = layout.windows().find(windowId);
    const auto size = sizeStates.find(windowId);
    const bool fullscreen = size != sizeStates.end() && size->second.first;
    const bool maximized = size != sizeStates.end() && size->second.second;
    switch (control) {
    case Spatial::FrameControl::Follow:
        return placed != layout.windows().end() && placed->second.follow ? QStringLiteral("Stop following") : QStringLiteral("Follow me");
    case Spatial::FrameControl::Main:
        return QStringLiteral("Make main");
    case Spatial::FrameControl::Pin:
        return placed != layout.windows().end() && placed->second.pinned ? QStringLiteral("Unpin") : QStringLiteral("Pin here");
    case Spatial::FrameControl::Size:
        return fullscreen ? QStringLiteral("Normal size") : maximized ? QStringLiteral("Fullscreen") : QStringLiteral("Maximize");

    case Spatial::FrameControl::Cinema:
        return layout.cinemaWindow() == windowId ? QStringLiteral("Leave cinema") : QStringLiteral("Cinema");
    case Spatial::FrameControl::Stereo:
        return placed != layout.windows().end() && placed->second.video3d ? QStringLiteral("Turn off 3D") : QStringLiteral("3D");
    case Spatial::FrameControl::Minimize:
        return QStringLiteral("Minimise");
    case Spatial::FrameControl::Close:
        return QStringLiteral("Close");
    default:
        return {};
    }
}

void XrCompositor::Impl::updateChromeArt()
{
    const int hovered = homeHovered();
    if (hovered >= 0 && hovered != homePlateArt && hovered < int(options.apps.size())) {
        paintArt(kHomePlateLayer, &FrameArt::homePlate, options.apps[size_t(hovered)].icon, options.frameTheme);
        homePlateArt = hovered;
    }
    if (!dragArt) {
        paintArt(kDragLayer, &FrameArt::dragBadge, options.frameTheme);
        dragArt = true;
    }
    if (dockOpen) {
        FrameArt::Dock state;
        state.keyboard = keyboardOpen;
        state.followAll = layout.followAll();
        state.reclined = reclined;
        state.settings = settingsWindow() != 0;
        state.gamepad = gameMode;
        state.liveView = liveView;
        state.notifications = int(notes.size());
        state.notificationsOpen = notesOpen;
        state.network = bridgeForStatus ? int(bridgeForStatus->network()) : 0;
        state.signal = bridgeForStatus ? bridgeForStatus->wifiSignal() : 0;
        state.vpn = bridgeForStatus && bridgeForStatus->vpn();
        state.volume = bridgeForStatus ? bridgeForStatus->volume() : -1;
        state.muted = bridgeForStatus && bridgeForStatus->muted();
        state.time = QTime::currentTime().toString(options.use24Hour ? QStringLiteral("HH:mm") : QStringLiteral("h:mm AP"));
        if (dockArt != state) {
            paintArt(kDockLayer, &FrameArt::dock, state, options.frameTheme);
            dockArt = state;
        }
    }
    // Notifications: the card and the dock's list, drawn again when they or the ray on them change.
    std::pair<int, int> cardHover{0, -1};
    std::pair<int, int> listHover{0, -1};
    for (int h : {1 - activeHand, activeHand}) { // the pointing hand last: it wins
        const std::optional<NoteHit> &on = notePressed[h] ? notePressed[h] : noteHits[h];
        if (on) {
            const int part = on->hit.part == Spatial::NotificationHit::Part::Action ? FrameArt::kHoveredAction + on->hit.action : int(on->hit.part);
            (on->card ? cardHover : listHover) = std::make_pair(part, on->hit.row);
        }
    }
    const auto artOf = [](const Notification &n) {
        return FrameArt::NotificationArt{n.app, n.summary, n.body, n.icon, n.critical, n.actions};
    };
    if (noteCardShown()) {
        const auto key = std::make_tuple(noteRevision, cardHover.first, cardHover.second);
        if (noteCardArt != key) {
            for (const Notification &n : notes) {
                if (n.id == noteCard) {
                    paintArt(kNoteCardLayer, &FrameArt::notificationCard, artOf(n), cardHover.first, options.frameTheme);
                }
            }
            noteCardArt = key;
        }
    }
    if (dockOpen && notesOpen) {
        const auto key = std::make_tuple(noteRevision, listHover.first, listHover.second);
        if (noteListArt != key) {
            QList<FrameArt::NotificationArt> shown;
            for (size_t i = 0; i < std::min(notes.size(), size_t(Spatial::NotificationLayout::kMaxRows)); ++i) {
                shown << artOf(notes[i]);
            }
            paintArt(kNoteListLayer, &FrameArt::notificationList, shown, int(notes.size()), listHover.second, listHover.first, options.frameTheme);
            noteListArt = key;
        }
    }
    QString runningKey = QStringLiteral("%1|%2|").arg(homeQuery).arg(homeSearching);
    for (const RunningWindow &w : runningWindows) {
        runningKey += QStringLiteral("%1:%2:%3:%4;").arg(w.windowId).arg(w.title).arg(w.minimized).arg(w.vrApp);
    }
    if (launcherOpen && (launcherArtPage != launcherPage || launcherArtRunning != runningKey)) {
        launcherArtRunning = runningKey;
        QList<FrameArt::RunningApp> runningApps;
        for (const RunningWindow &w : runningWindows) {
            runningApps.push_back({w.title, w.vr ? QImage() : iconForApp(w.appId), w.minimized, w.vr});
        }
        QStringList names;
        QList<QImage> icons;
        const std::vector<int> shown = homeApps();
        const size_t first = size_t(launcherPage) * Spatial::LauncherGrid::kPerPage;
        for (size_t i = first; i < std::min(shown.size(), first + Spatial::LauncherGrid::kPerPage); ++i) {
            names << options.apps[size_t(shown[i])].name;
            icons << options.apps[size_t(shown[i])].icon;
        }
        paintArt(kLauncherLayer, &FrameArt::launcher, names, icons, launcherPage, Spatial::LauncherGrid::pages(int(shown.size())),
                                                                    runningApps, homeQuery, homeSearching, options.frameTheme);
        launcherArtPage = launcherPage;
    }
    bool barHovered = keyboardGrab.has_value();
    for (int h = 0; h < 2; ++h) {
        barHovered |= keyHits[h] && keyHits[h]->bar;
    }
    const int barState = keyboardGrab ? int(FrameArt::State::Pressed) : barHovered ? int(FrameArt::State::Hovered) : int(FrameArt::State::Shown);
    if (keyboardBarArt != barState) {
        paintArt(kKeyboardBarLayer, &FrameArt::bar, false, kKeyboardBarWidth, FrameArt::State(barState), options.frameTheme);
        keyboardBarArt = barState;
    }
    bool dockBarHovered = dockGrab.has_value();
    for (int h = 0; h < 2; ++h) {
        dockBarHovered |= dockHits[h] && dockHits[h]->bar;
    }
    const int dockBarState = dockGrab ? int(FrameArt::State::Pressed) : dockBarHovered ? int(FrameArt::State::Hovered) : int(FrameArt::State::Shown);
    if (dockOpen && dockBarArt != dockBarState) {
        paintArt(kDockBarLayer, &FrameArt::bar, false, kDockBarWidth, FrameArt::State(dockBarState), options.frameTheme);
        dockBarArt = dockBarState;
    }
    const std::array<bool, 4> keyboardState{keyboard.shift(), keyboard.capsLock(), keyboard.ctrl(), keyboard.alt()};
    if (keyboardArt != keyboardState) {
        paintArt(kKeyboardLayer, &FrameArt::keyboard, keyboard, options.frameTheme);
        keyboardArt = keyboardState;
    }
    layoutChrome(); // after this frame's moves
    const auto now = Clock::now();
    for (auto &[id, c] : chrome) {
        const auto placed = layout.windows().find(id);
        if (placed == layout.windows().end()) {
            continue;
        }
        const Spatial::SpatialWindow &window = placed->second;
        const bool dragged = (chromeDrag && chromeDrag->windowId == id) || layout.grabbedWindow() == id;
        c.hovered = Spatial::FrameControl::None;
        for (int h : {1 - activeHand, activeHand}) { // the pointing hand last: it wins
            if (chromeHits[h] && chromeHits[h]->windowId == id && !(chromeDrag && chromeDrag->hand == h)) {
                c.hovered = chromeHits[h]->control;
            }
        }
        // RIFT_HOME_TEST_FRAME_SHOWN=1 (desk checks): every window's frame shows, wherever the ray is.
        static const bool frameShown = qEnvironmentVariableIntValue("RIFT_HOME_TEST_FRAME_SHOWN") == 1;
        c.visible = frameShown || dragged || now - c.lastNear < std::chrono::milliseconds(600);
        const auto stateOf = [&](Spatial::FrameControl control) {
            if (chromeDrag && chromeDrag->windowId == id && chromeDrag->control == control) {
                return FrameArt::State::Pressed;
            }
            if (c.hovered == control || (control == Spatial::FrameControl::Grab && layout.grabbedWindow() == id)) {
                return FrameArt::State::Hovered;
            }
            return c.visible ? FrameArt::State::Shown : FrameArt::State::Idle;
        };
        const float u = c.frame.unit;

        FrameArt::Menu menu;
        menu.hovered = menuIndex(c.hovered);
        menu.pressed = chromeDrag && chromeDrag->windowId == id ? menuIndex(chromeDrag->control) : -1;
        menu.follow = window.follow;
        menu.pinned = window.pinned;
        menu.cinema = layout.cinemaWindow() == id;
        menu.stereo = window.video3d;
        menu.with3d = Spatial::menuHas3d;
        const auto size = sizeStates.find(id);
        if (size != sizeStates.end()) {
            menu.size = size->second.first ? FrameArt::SizeAction::Restore
                : size->second.second      ? FrameArt::SizeAction::Fullscreen
                                           : FrameArt::SizeAction::Maximize;
        }
        if (c.menuArt != menu) {
            paintArt(chromeLayer(id, kMenuPart), &FrameArt::menu, menu, options.frameTheme);
            c.menuArt = menu;
        }
        if (c.frame.aspectsShown) {
            const int pressedButton = chromeDrag && chromeDrag->windowId == id ? Spatial::rowIndex(chromeDrag->control) : -1;
            const std::tuple key{Spatial::shapeLit(window.widthPx, window.heightPx, window.naturalWidthPx, window.naturalHeightPx), window.vibrant ? 1 : 0,
                                 Spatial::rowIndex(c.hovered), pressedButton, FrameArt::aspectRatio(window.naturalWidthPx, window.naturalHeightPx)};
            if (c.aspectArt != key) {
                const float own = window.naturalHeightPx > 0 ? float(window.naturalWidthPx) / float(window.naturalHeightPx) : 0.0f;
                paintArt(chromeLayer(id, kAspectPart), &FrameArt::aspectBar, std::get<0>(key), std::get<1>(key), std::get<2>(key), std::get<3>(key),
                         std::get<4>(key), own, options.frameTheme);
                c.aspectArt = key;
            }
        }
        if (statsShown(id, c)) {
            const QStringList lines = statsFor(id, c);
            if (!lines.isEmpty() && lines != c.statsArt) {
                paintArt(chromeLayer(id, kStatsPart), &FrameArt::stats, lines, options.frameTheme);
                c.statsArt = lines;
            }
        }
        const QString text = labelFor(id, c.hovered);
        if (!text.isEmpty() && text != c.labelArt && menuIndex(c.hovered) >= 0) {
            paintArt(chromeLayer(id, kLabelPart), &FrameArt::label, text, options.frameTheme);
            c.labelArt = text;
        }
        // The strips: painted again when a control in them changes its look or moves (frameStrip's grid).
        using Kind = FrameArt::StripPart::Kind;
        using Control = Spatial::FrameControl;
        const auto slot = [&](Kind kind, const Spatial::FrameRect &rect, bool shown, Control control, int value = 0) {
            return FrameArt::StripSlot{kind, rect, shown, stateOf(control), value};
        };
        const auto paintStrip = [&](int part, std::optional<FrameArt::Strip> &art, Spatial::FrameRect &place, const std::vector<FrameArt::StripSlot> &places) {
            auto [strip, rect] = FrameArt::frameStrip(places, u);
            place = rect;
            if (art != strip) {
                paintArt(chromeLayer(id, part), &FrameArt::strip, strip, options.frameTheme);
                art = std::move(strip);
            }
        };
        // The curvature slider (track lit with the knob, the knob where the curvature is, the flat dot) only where windows
        // can bend; the resize button not on a fullscreen window (its size in pixels is the screen's; the scale handle
        // makes it bigger), except the cinema screen: any size and shape, the app fills it.
        const float knob = Spatial::FrameLayout::kKnob * u;
        const Spatial::FrameRect knobRect{c.frame.knobX(window.curvature), c.frame.curve.y, knob, knob};
        paintStrip(kTopStrip, c.topArt, c.topStrip,
                   {slot(Kind::LockDot, c.frame.lock, true, Control::Lock, window.locked ? 1 : 0),
                    slot(Kind::Bar, c.frame.curve, cylinderLayers, Control::Curve), slot(Kind::Knob, knobRect, cylinderLayers, Control::Curve),
                    slot(Kind::FlatDot, c.frame.resetCurve, cylinderLayers, Control::ResetCurve),
                    slot(Kind::ResizeDot, c.frame.resize, resizable(window), Control::Resize)});
        paintStrip(kSideStrip, c.sideArt, c.sideStrip,
                   {slot(Kind::VerticalBar, c.frame.tilt, true, Control::Tilt), slot(Kind::ResetDot, c.frame.resetTilt, true, Control::ResetTilt)});
        paintStrip(kBottomStrip, c.bottomArt, c.bottomStrip,
                   {slot(Kind::Bar, c.frame.grab, true, Control::Grab),
                    slot(Kind::ScaleCorner, c.frame.scale, true, Control::Scale, int(std::lround(c.frame.cornerRadius / u * 1000.0f)))});
    }
}

bool XrCompositor::Impl::selfTestHand(XrInput::Hand &hand)
{
    if (!focused) {
        return false;
    }
    if (!selfTestSeenFocus) {
        selfTestSeenFocus = true;
        focusedAt = Clock::now();
    }
    const float t = std::chrono::duration<float>(Clock::now() - focusedAt).count();
    if (t < 4.0f || t > 130.0f || layout.windows().empty()) {
        return false;
    }
    if (selfTestWindow == 0) {
        selfTestWindow = layout.windows().begin()->first;
    }
    const auto it = layout.windows().find(selfTestWindow);
    if (it == layout.windows().end()) {
        return false;
    }
    const auto step = [&](int n, const QString &what) {
        if (selfTestStep < n) {
            selfTestStep = n;
            qCInfo(lcXr).noquote() << "self-test:" << what;
        }
    };
    // A hand below and right of the head, as a controller is held.
    const Spatial::Vec3 origin = head.transform({0.15f, -0.25f, -0.1f});
    const Spatial::Vec3 toWindow = (it->second.pose.position - origin).normalized();
    Spatial::Vec3 direction = toWindow;
    if (t < 6.0f) {
        step(1, QStringLiteral("point at the centre of window %1").arg(selfTestWindow));
        if (t >= 5.0f && t < 5.15f) {
            step(2, QStringLiteral("click"));
            hand.trigger = 1.0f;
        }
    } else if (t < 8.5f) {
        if (selfTestStep < 3) {
            selfTestGrabDirection = toWindow;
        }
        // To the left: away from the second window (on the right), so its frame stays clear of it.
        step(3, QStringLiteral("grab it and turn the ray 15 degrees to the left"));
        hand.squeeze = 1.0f;
        const float k = std::clamp((t - 6.2f) / 2.0f, 0.0f, 1.0f);
        direction = Spatial::Quat::fromYaw(Spatial::radians(15.0f * k)).rotate(selfTestGrabDirection);
    } else if (t < 9.0f) {
        step(4, QStringLiteral("let go"));
        direction = Spatial::Quat::fromYaw(Spatial::radians(15.0f)).rotate(selfTestGrabDirection);
    } else if (t < 10.0f) {
        step(5, QStringLiteral("point at it again and scroll down"));
        if (t < 9.6f) {
            hand.stickY = -0.6f;
        }
    } else if (t < 12.0f) {
        step(6, QStringLiteral("rest"));
    } else {
        // The window frame: scale handle, tilt bar, the menu's pin and size buttons.
        const auto framed = chrome.find(selfTestWindow);
        if (framed == chrome.end()) {
            return false;
        }
        const Spatial::FrameLayout &f = framed->second.frame;
        const Spatial::Pose &surface = framed->second.surface;
        const auto toward = [&](Spatial::Vec3 local) {
            return (surface.transform(local) - origin).normalized();
        };
        const auto towardOn = [&](float x, float y) { // on its surface, flat or curved
            return (layout.pointOn(it->second, x, y).position - origin).normalized();
        };
        if (t < 13.0f) {
            step(8, QStringLiteral("point at the scale handle's bottom arm (the frame shows)"));
            selfTestLocal = {f.scale.x - f.scale.width / 2.0f + 0.02f * f.unit, -f.windowHeight / 2.0f - (Spatial::FrameLayout::kGap + Spatial::FrameLayout::kBarThickness / 2.0f) * f.unit, 0.0f};
            direction = toward(selfTestLocal);
        } else if (t < 14.5f) {
            step(9, QStringLiteral("drag it outward: 1.25 times as large"));
            hand.trigger = 1.0f;
            const float k = 1.0f + 0.25f * std::clamp((t - 13.2f) / 1.0f, 0.0f, 1.0f);
            direction = toward(selfTestLocal * k);
        } else if (t < 15.0f) {
            step(10, QStringLiteral("let go"));
            direction = toward(selfTestLocal * 1.25f);
        } else if (t < 16.0f) {
            if (selfTestStep < 11) {
                selfTestLocal = {f.tilt.x, f.tilt.y, 0.0f};
            }
            step(11, QStringLiteral("tilt bar: thumbstick up half way for half a second (the face turns up about 12 degrees)"));
            direction = toward(selfTestLocal);
            if (t >= 15.3f && t < 15.8f) {
                hand.stickY = 0.5f;
            }
        } else if (t < 17.0f) {
            step(12, QStringLiteral("click Pin (the thumbstick tilted the window to %1 degrees)").arg(it->second.tilt * 180.0f / float(M_PI), 0, 'f', 1));
            direction = toward({f.buttons[2].x, f.buttons[2].y, 0.0f});
            if (t >= 16.4f && t < 16.6f) {
                hand.trigger = 1.0f;
            }
        } else if (t < 30.0f) {
            step(13, QStringLiteral("hover the size button (frame and its label stay for the captures)"));
            direction = toward({f.buttons[3].x, f.buttons[3].y, 0.0f});
        } else if (t < 31.0f) {
            step(14, QStringLiteral("click the size button (maximize)"));
            direction = toward({f.buttons[3].x, f.buttons[3].y, 0.0f});
            if (t >= 30.3f && t < 30.5f) {
                hand.trigger = 1.0f;
            }
        } else if (t < 32.5f) {
            step(15, QStringLiteral("click Make main"));
            direction = toward({f.buttons[1].x, f.buttons[1].y, 0.0f});
            if (t >= 31.3f && t < 31.5f) {
                hand.trigger = 1.0f;
            }
        } else if (t < 33.5f) {
            step(16, keyboardOpen ? QStringLiteral("the keyboard is open already (Konsole's terminal is a text field)")
                                  : QStringLiteral("open the keyboard (as the dock's button does)"));
            if (!keyboardOpen) {
                openKeyboard(false, Spatial::azimuthOf(head.forward()));
            }
        } else if (t < 45.0f && keyboardOpen) {
            // Type "hi" and Enter (one key a second), then rest on K for the captures.
            const auto keyIndex = [&](const char *label) {
                for (size_t i = 0; i < keyboard.keys().size(); ++i) {
                    if (keyboard.keys()[i].label == QLatin1String(label)) {
                        return int(i);
                    }
                }
                return 0;
            };
            const char *sequence[] = {"h", "i", "Enter"};
            const int slot = int(t - 33.5f);
            const char *label = slot < 3 ? sequence[slot] : "k";
            step(17 + std::min(slot, 3), slot < 3 ? QStringLiteral("type %1 on the keyboard").arg(QLatin1String(label))
                                                  : QStringLiteral("rest on K (the keyboard stays for the captures)"));
            const Spatial::KeyRect &r = keyboard.rects()[size_t(keyIndex(label))];
            direction = (keyboardPose.transform({r.x, r.y, 0.0f}) - origin).normalized();
            const float within = (t - 33.5f) - float(slot);
            if (slot < 3 && within >= 0.4f && within < 0.6f) {
                hand.trigger = 1.0f;
            }
        } else if (t < 46.0f) {
            step(21, QStringLiteral("press the left menu button: the launcher"));
            if (!launcherOpen) {
                openLauncher(true);
            }
        } else if (t < 53.0f && launcherOpen) {
            // Rest on Konsole's cell (captures), then start a second Konsole from it.
            int index = 0;
            for (size_t i = 0; i < options.apps.size(); ++i) {
                if (options.apps[i].name == QLatin1String("Konsole")) {
                    index = int(i);
                }
            }
            launcherPage = index / Spatial::LauncherGrid::kPerPage;
            float x = 0.0f;
            float y = 0.0f;
            Spatial::LauncherGrid::cellCentre(index % Spatial::LauncherGrid::kPerPage, x, y);
            step(22, QStringLiteral("point at %1 in the launcher, then start it").arg(options.apps.empty() ? QString() : options.apps[size_t(index)].name));
            direction = (launcherPose.transform({x, y, 0.0f}) - origin).normalized();
            if (t >= 52.4f && t < 52.6f) {
                hand.trigger = 1.0f;
            }
        } else if (t < 56.0f) {
            step(23, QStringLiteral("press X: the dock"));
            if (!dockOpen) {
                openDock(true);
            }
            if (launcherOpen) {
                openLauncher(false);
            }
        } else if (t < 62.0f) {
            step(24, QStringLiteral("cinema mode for window %1 (as its menu's Cinema button)").arg(selfTestWindow));
            if (layout.cinemaWindow() != selfTestWindow) {
                selfTestMenu = Spatial::FrameControl::Cinema;
            }
        } else if (t < 64.0f) {
            step(25, QStringLiteral("leave cinema mode"));
            if (layout.cinemaWindow() == selfTestWindow) {
                selfTestMenu = Spatial::FrameControl::Cinema;
            }
        } else if (t < 65.0f) {
            // Back from cinema the window is maximized again: its size button makes it fullscreen (done as the button
            // does: a Konsole started from home may stand in front of the button by now).
            if (selfTestStep < 26) {
                selfTestMenu = Spatial::FrameControl::Size;
            }
            step(26, QStringLiteral("the size button (fullscreen)"));
        } else if (t < 67.0f) {
            step(27, QStringLiteral("point at the fullscreen window's scale handle"));
            selfTestLocal = {f.scale.x - f.scale.width / 2.0f + 0.02f * f.unit, -f.windowHeight / 2.0f - (Spatial::FrameLayout::kGap + Spatial::FrameLayout::kBarThickness / 2.0f) * f.unit, 0.0f};
            direction = toward(selfTestLocal);
        } else if (t < 68.5f) {
            // A fullscreen window's scale snapped back every frame.
            step(28, QStringLiteral("drag it inward: 0.8 times as large"));
            hand.trigger = 1.0f;
            const float k = 1.0f - 0.2f * std::clamp((t - 67.2f) / 1.0f, 0.0f, 1.0f);
            direction = toward(selfTestLocal * k);
        } else if (t < 72.0f) {
            step(29, QStringLiteral("let go and wait (the screen must keep its new size)"));
            direction = toward(selfTestLocal * 0.8f);
        } else if (t < 73.0f) {
            // The curvature slider above the window.
            step(30, QStringLiteral("point at the curvature slider's knob"));
            direction = towardOn(f.knobX(it->second.curvature), f.curve.y);
        } else if (t < 74.5f) {
            step(31, QStringLiteral("drag the knob right to 0.6 (the window bends)"));
            hand.trigger = 1.0f;
            const float k = std::clamp((t - 73.2f) / 1.0f, 0.0f, 1.0f);
            direction = towardOn(f.knobX(0.6f * k), f.curve.y);
        } else if (t < 76.0f) {
            step(32, QStringLiteral("let go"));
            direction = towardOn(f.knobX(0.6f), f.curve.y);
        } else if (t < 77.0f) {
            step(33, QStringLiteral("thumbstick right half way for half a second on the slider (about +0.15)"));
            direction = towardOn(f.knobX(it->second.curvature), f.curve.y);
            if (t >= 76.3f && t < 76.8f) {
                hand.stickX = 0.5f;
            }
        } else if (t < 82.0f) {
            step(34, QStringLiteral("rest on the slider (frame and the curved window for the captures)"));
            direction = towardOn(f.knobX(it->second.curvature), f.curve.y);
        } else if (t < 90.0f) {
            // The dock's gear: the Settings app opens in front.
            if (selfTestStep < 35) {
                selfTestDock = Spatial::DockItem::Settings;
            }
            step(35, QStringLiteral("the dock's Settings button (Settings opens)"));
        } else if (t < 92.0f) {
            // Minimize and back through Home's running apps.
            if (selfTestStep < 36) {
                selfTestMenu = Spatial::FrameControl::Minimize;
            }
            step(36, QStringLiteral("minimize window %1 (its menu's Minimise)").arg(selfTestWindow));
        } else if (t < 94.0f) {
            step(37, QStringLiteral("open home (the running apps under the apps)"));
            if (!launcherOpen) {
                openLauncher(true);
            }
        } else if (t < 97.0f && launcherOpen) {
            int card = 0;
            for (size_t i = 0; i < runningWindows.size(); ++i) {
                if (runningWindows[i].windowId == selfTestWindow) {
                    card = int(i);
                }
            }
            float cx, cy, cw, ch;
            Spatial::LauncherGrid::card(card, int(runningWindows.size()), cx, cy, cw, ch);
            step(38, QStringLiteral("point at window %1's card and tap it (back in front)").arg(selfTestWindow));
            direction = (launcherPose.transform({cx - cw * 0.25f, cy, 0.0f}) - origin).normalized();
            if (t >= 96.0f && t < 96.2f) {
                hand.trigger = 1.0f;
            }
        } else if (t < 99.0f) {
            step(39, QStringLiteral("rest"));
        } else if (t < 100.5f) {
            // Search: tap the field, type "kon" and Enter: Konsole starts.
            step(40, QStringLiteral("open home and tap its search field"));
            if (!launcherOpen) {
                openLauncher(true);
            }
            float sx, sy, sw, sh;
            Spatial::LauncherGrid::searchField(sx, sy, sw, sh);
            direction = (launcherPose.transform({sx, sy, 0.0f}) - origin).normalized();
            if (t >= 100.0f && t < 100.2f) {
                hand.trigger = 1.0f;
            }
        } else if (t < 104.5f && keyboardOpen) {
            const char *sequence[] = {"k", "o", "n", "Enter"};
            const int slot = std::min(int(t - 100.5f), 3);
            step(41 + slot, QStringLiteral("type %1 into the search").arg(QLatin1String(sequence[slot])));
            int keyIndex = 0;
            for (size_t i = 0; i < keyboard.keys().size(); ++i) {
                if (keyboard.keys()[i].label == QLatin1String(sequence[slot])) {
                    keyIndex = int(i);
                }
            }
            const Spatial::KeyRect &r = keyboard.rects()[size_t(keyIndex)];
            direction = (keyboardPose.transform({r.x, r.y, 0.0f}) - origin).normalized();
            const float within = (t - 100.5f) - float(slot);
            if (within >= 0.4f && within < 0.6f) {
                hand.trigger = 1.0f;
            }
        } else if (t < 109.0f) {
            step(45, QStringLiteral("rest"));
        } else if (t < 115.0f && settingsWindow() && chrome.contains(settingsWindow())) {
            // The resize handle, on the Settings window (in front by now): 1.2 times as large in pixels.
            const int target = settingsWindow();
            const Spatial::FrameLayout &g = chrome.at(target).frame;
            const Spatial::SpatialWindow &sw = layout.windows().at(target);
            if (t < 110.0f || selfTestStep < 47) {
                step(47, QStringLiteral("point at window %1's resize button (top-right)").arg(target));
                selfTestLocal = {g.resize.x, g.resize.y, 0.0f};
                direction = (layout.pointOn(sw, selfTestLocal.x, selfTestLocal.y).position - origin).normalized();
            } else if (t < 112.0f) {
                step(48, QStringLiteral("drag it outward: 1.2 times the pixels"));
                hand.trigger = 1.0f;
                const float k = 1.0f + 0.2f * std::clamp((t - 110.3f) / 1.2f, 0.0f, 1.0f);
                direction = (layout.pointOn(sw, selfTestLocal.x * k, selfTestLocal.y * k).position - origin).normalized();
            } else {
                // Let go where the drag ended (a hand stays on the handle as the trigger is released).
                step(49, QStringLiteral("let go (the app lays itself out at its new size)"));
                direction = (layout.pointOn(sw, selfTestLocal.x * 1.2f, selfTestLocal.y * 1.2f).position - origin).normalized();
            }
        } else if (t < 118.0f) {
            step(50, QStringLiteral("rest"));
        } else if (t < 126.0f) {
            // Notifications (the test sends two with notify-send): the dock's list, the newest
            // closed with its x, then "Clear all".
            if (selfTestStep < 51) {
                step(51, QStringLiteral("open the dock and its notifications (%1 of them)").arg(notes.size()));
                if (!dockOpen) {
                    openDock(true);
                }
                selfTestDock = Spatial::DockItem::Notifications;
            }
            const int count = int(notes.size());
            const std::vector<int> actions = noteListActions();
            if (t >= 119.0f && t < 120.0f && count > 0 && Spatial::NotificationLayout::actionsOf(actions, 0) > 0) {
                // The newest's first action button (notify-send -A prints the key it gets).
                if (selfTestStep < 52) {
                    step(52, QStringLiteral("the newest notification's first action button"));
                }
                const Spatial::FrameRect r = Spatial::NotificationLayout::actionOf(Spatial::NotificationLayout::listCard(0, count, actions), 0,
                                                                                    Spatial::NotificationLayout::actionsOf(actions, 0));
                direction = (noteListPose().transform({r.x, r.y, 0.0f}) - origin).normalized();
                if (t >= 119.5f && t < 119.7f) {
                    hand.trigger = 1.0f;
                }
            } else if (t >= 120.0f && t < 122.5f && count > 0 && (selfTestStep < 54 || t < 121.3f)) {
                step(53, QStringLiteral("close the newest notification (its x)"));
                const Spatial::FrameRect r = Spatial::NotificationLayout::closeOf(Spatial::NotificationLayout::listCard(0, count, actions));
                direction = (noteListPose().transform({r.x, r.y, 0.0f}) - origin).normalized();
                if (t >= 121.0f && t < 121.2f) {
                    hand.trigger = 1.0f;
                }
            } else if (t >= 123.0f && t < 125.5f && count > 0) {
                step(54, QStringLiteral("clear all"));
                const Spatial::FrameRect r = Spatial::NotificationLayout::clearAll(count, actions);
                direction = (noteListPose().transform({r.x, r.y, 0.0f}) - origin).normalized();
                if (t >= 124.0f && t < 124.2f) {
                    hand.trigger = 1.0f;
                }
            }
        } else {
            step(55, QStringLiteral("done"));
            if (!selfTestReported) {
                selfTestReported = true;
                const Spatial::SpatialWindow &w = it->second;
                qCInfo(lcXr).noquote() << QStringLiteral("self-test result: window %1 scale %2 (%7 m wide, fullscreen %8), tilt %3 degrees, pinned %4, frame %5, keyboard %6, curvature %9")
                                              .arg(selfTestWindow)
                                              .arg(w.scale, 0, 'f', 3)
                                              .arg(w.tilt * 180.0f / float(M_PI), 0, 'f', 1)
                                              .arg(w.pinned ? QStringLiteral("yes") : QStringLiteral("no"))
                                              .arg(framed->second.visible ? QStringLiteral("shown") : QStringLiteral("hidden"))
                                              .arg(keyboardOpen ? QStringLiteral("open") : QStringLiteral("closed"))
                                              .arg(layout.widthMeters(w), 0, 'f', 2)
                                              .arg(w.fullscreen ? QStringLiteral("yes") : QStringLiteral("no"))
                                              .arg(QStringLiteral("%1 (radius %2 m), settings window %3")
                                                       .arg(w.curvature, 0, 'f', 2)
                                                       .arg(layout.curveRadius(w), 0, 'f', 2)
                                                       .arg(settingsWindow() ? QStringLiteral("open") : QStringLiteral("not open"))
                                                   + QStringLiteral(", minimized %1, running apps %2, notifications %3 (list %4)")
                                                         .arg(w.minimized ? QStringLiteral("yes") : QStringLiteral("no"))
                                                         .arg(runningWindows.size())
                                                         .arg(notes.size())
                                                         .arg(notesOpen ? QStringLiteral("shown") : QStringLiteral("hidden")));
            }
        }
    }
    hand.tracked = true;
    hand.aim = {lookAlong(direction), origin};
    return true;
}

void XrCompositor::Impl::saveLayout(bool force)
{
    if (layout.takeDirty()) {
        savePending = true;
    }
    if (!savePending || options.stateFile.isEmpty() || (!force && Clock::now() - lastSave < std::chrono::seconds(1))) {
        return;
    }
    QJsonObject state = layout.save();
    // Where the dock and the keyboard open, relative to the gaze (as the user left them).
    state.insert(QStringLiteral("dock"), QJsonObject{{QStringLiteral("azimuth"), dockAzimuth},
                                                     {QStringLiteral("distance"), dockDistance},
                                                     {QStringLiteral("height"), dockHeight}});
    state.insert(QStringLiteral("keyboard"), QJsonObject{{QStringLiteral("azimuth"), keyboardAzimuth},
                                                         {QStringLiteral("distance"), keyboardDistance},
                                                         {QStringLiteral("height"), keyboardHeight}});
    QByteArray bytes = QJsonDocument(state).toJson();
    if (force) {
        // The last one (Rift Home ending): an earlier one still being written goes first, then this, before returning.
        layoutWriter.reset();
        FileWriter::write(options.stateFile, bytes);
    } else {
        if (!layoutWriter) {
            layoutWriter = std::make_shared<FileWriter>();
        }
        layoutWriter->post(options.stateFile, std::move(bytes));
    }
    savePending = false;
    lastSave = Clock::now();
}

namespace
{

//! The room from @p path, sized for the panel; @p panorama: it is a 360-degree image (else a photo in front). Null when
//! the file cannot be read. Takes a moment (a photo becomes a panorama): never on the frame loop.
RoomImage roomFromFile(const QString &path, float angle, bool equirectLayers, bool &panorama)
{
    if (path.endsWith(QLatin1String(".riftroom"), Qt::CaseInsensitive)) {
        // A room package: its sky (linear HDR, at its own size: a smaller one made the mountains blocky) for the
        // sky layer, and its 3D scene made ready for the GPU (pictures with mip levels, the sky for reflections).
        const auto started = std::chrono::steady_clock::now();
        QString error;
        auto prepared = Room::prepare(path, &error);
        if (!prepared) {
            qCWarning(lcXr).noquote() << "room" << path << "cannot be shown:" << error << "- the room stays black";
            return {};
        }
        RoomImage room;
        room.halves = Graphics::toHalfRgba(prepared->sky, 1.0f, std::numeric_limits<int>::max(), room.width, room.height, Room::kSkyHighlightLimit);
        room.peak = roomPeak(room.halves);
        prepared->sky = Graphics::HdrImage(); // the layer's copy is made
        panorama = true;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        qCInfo(lcXr).noquote() << QStringLiteral("room \"%1\" (%2): sky %3x%4 (peak %5x white), %6 triangles, %7 animation(s), windows within %8 m and %9 m above the floor; ready in %10 ms")
                                      .arg(prepared->manifest.name, path)
                                      .arg(room.width)
                                      .arg(room.height)
                                      .arg(double(room.peak), 0, 'f', 1)
                                      .arg(prepared->scene.triangleCount())
                                      .arg(prepared->scene.animations.size())
                                      .arg(double(prepared->nearest), 0, 'f', 2)
                                      .arg(double(Spatial::SpatialLayout::kFloorMargin), 0, 'f', 2)
                                      .arg(ms);
        for (const QString &note : prepared->notes) {
            qCInfo(lcXr).noquote() << "room:" << note;
        }
        room.scene = std::make_shared<Room::PreparedRoom>(std::move(*prepared));
        return room;
    }
    if (path.endsWith(QLatin1String(".hdr"), Qt::CaseInsensitive)) {
        // A Radiance HDR panorama: its light as authored (1.0 white, as image viewers and Blender show it; a night or
        // twilight scene stays as dark as it was made, it is not brightened to an average), the highlights (windows,
        // lamps, the sun) above white, rolled off towards 25x (about 2000 nits) so a sun does not set the runtime's peak.
        const auto hdr = Graphics::loadRadianceHdr(path);
        if (!hdr) {
            qCWarning(lcXr).noquote() << "environment" << path
                                      << (QFileInfo::exists(path) ? "is not a Radiance HDR file this reads" : "does not exist") << ": the room stays black";
            return {};
        }
        RoomImage room;
        room.halves = Graphics::toHalfRgba(*hdr, 1.0f, kRoomPanoramaWidth, room.width, room.height, 25.0f);
        room.peak = roomPeak(room.halves);
        panorama = true;
        qCInfo(lcXr).noquote() << "environment" << path << QStringLiteral("%1x%2").arg(room.width).arg(room.height)
                               << "as an HDR panorama around (linear light, 16-bit float; peak"
                               << QString::number(room.peak, 'f', 1) + QStringLiteral("x white, the same wherever one looks)");
        return room;
    }
    QImage image(path);
    if (image.isNull()) {
        qCWarning(lcXr).noquote() << "environment" << path << "could not be read: the room stays black";
        return {};
    }
    // Sized to the panel's sharpness (about 13 pixels a degree; the runtime samples without mip levels). A photo
    // becomes a panorama around the user where the runtime has equirect layers.
    const bool isPanorama = std::fabs(float(image.width()) / float(image.height()) - 2.0f) < 0.02f;
    panorama = isPanorama || equirectLayers;
    const int width = panorama ? kRoomPanoramaWidth : 2048;
    if (panorama && !isPanorama) {
        // From a copy at about the size it is shown at (the photo itself can be 6000 pixels wide).
        const int front = int(width * angle / 360.0f);
        if (image.width() > front) {
            image = image.scaledToWidth(front, Qt::SmoothTransformation);
        }
        image = panoramaFromPhoto(image.convertToFormat(QImage::Format_RGBA8888_Premultiplied), angle, width);
    } else if (image.width() > width) {
        image = image.scaledToWidth(width, Qt::SmoothTransformation);
    }
    image = image.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    qCInfo(lcXr).noquote() << "environment" << path << QStringLiteral("%1x%2").arg(image.width()).arg(image.height())
                           << (isPanorama ? QStringLiteral("as a 360-degree panorama")
                               : panorama ? QStringLiteral("as a room around: the photo %1 degrees wide in front, its glow all around").arg(angle)
                                          : QStringLiteral("as a photo in front, curved"));
    RoomImage room;
    room.sdr = image;
    room.width = image.width();
    room.height = image.height();
    return room;
}

//! The room's image for its layer: an opaque 8-bit sRGB image, or 16-bit floats described as linear light (BT.709).
/*!
 * The brightness that 0.02 % of an HDR room's pixels reach, relative to white (the runtime's own rule for a layer's
 * peak, so a lone sparkle does not set it); at least white. Every 4th pixel: enough for a panorama.
 */
float roomPeak(const QByteArray &halves)
{
    const auto *h = reinterpret_cast<const qfloat16 *>(halves.constData());
    const size_t pixels = size_t(halves.size()) / 8;
    std::vector<float> values;
    values.reserve(pixels / 4 + 1);
    for (size_t i = 0; i < pixels; i += 4) {
        values.push_back(std::max({float(h[i * 4]), float(h[i * 4 + 1]), float(h[i * 4 + 2])}));
    }
    if (values.empty()) {
        return 1.0f;
    }
    const auto at = values.begin() + std::ptrdiff_t(double(values.size() - 1) * 0.9998);
    std::nth_element(values.begin(), at, values.end());
    return std::max(1.0f, *at);
}

std::unique_ptr<BufferHandoff> roomBuffer(const RoomImage &room)
{
    if (room.halves.isEmpty()) {
        return imageBuffer(room.sdr, true);
    }
    auto buffer = std::make_unique<BufferHandoff>();
    buffer->kind = BufferHandoff::Kind::Shm;
    buffer->drmFormat = DRM_FORMAT_ABGR16161616F;
    buffer->width = room.width;
    buffer->height = room.height;
    buffer->stride = room.width * 8;
    buffer->pixels = room.halves;
    Color::SurfaceColorDescription linear;
    linear.tagged = true;
    linear.transferNamed = WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_EXT_LINEAR;
    linear.primariesNamed = WP_COLOR_MANAGER_V1_PRIMARIES_SRGB;
    buffer->plan = Color::planLayer(linear, Color::PixelKind::Float16);
    if (room.peak > 0.0f) {
        const float white = buffer->plan.hdr.referenceWhiteNits > 0.0f ? buffer->plan.hdr.referenceWhiteNits : 203.0f;
        buffer->plan.hdr.maxCllNits = room.peak * white;
    }
    buffer->alpha = false; // opaque: alpha 1 everywhere
    return buffer;
}

} // namespace

void XrCompositor::Impl::loadEnvironment()
{
    // Before the session runs frames: turning a photo into a room takes a moment.
    if (!options.environment.isEmpty() && !isLiveRoom(options.environment)) {
        environmentImage = roomFromFile(options.environment, options.environmentAngle, equirectLayers, environmentPanorama);
    }
}

void XrCompositor::Impl::startLiveRoom()
{
    liveRoom = makeLiveRoom(liveViewSource);
    if (!liveRoom) {
        qCWarning(lcXr).noquote() << "live view:" << liveViewSource << "cannot be shown (not built in, or its experimental feature is off)";
        return;
    }
    qCInfo(lcXr).noquote() << "live view:" << liveViewSource << "started (experimental): full screen";
    if (liveMeasured.empty()) {
        loadLiveMeasures();
    }
    liveMeasureAgain = options.liveRoom.value(QStringLiteral("measureAgain")); // a press from before this start is done
    liveMeasuringWanted = true;
    livePictureAt = Clock::now();
    livePictureStale = false;
    if (const QString folder = qEnvironmentVariable("RIFT_HOME_LIVE_RECORD"); !folder.isEmpty() && QDir().mkpath(folder)) {
        liveHeadsRecord = std::make_unique<QFile>(QDir(folder).filePath(QStringLiteral("heads.csv")));
        livePlacedRecord = std::make_unique<QFile>(QDir(folder).filePath(QStringLiteral("placed.csv")));
        if (liveHeadsRecord->open(QIODevice::WriteOnly | QIODevice::Text) && livePlacedRecord->open(QIODevice::WriteOnly | QIODevice::Text)) {
            liveHeadsRecord->write("time_ns,located_ns,qx,qy,qz,qw,x,y,z\n");
            livePlacedRecord->write("taken_ns,captured_ns,arrived_ns,age_ms,fov_degrees,qx,qy,qz,qw,width,key,"
                                    "hqx,hqy,hqz,hqw,hx,hy,hz,lqx,lqy,lqz,lqw,lx,ly,lz,cx,cy,cz\n");
            qCInfo(lcXr).noquote() << "live room: recording head poses and placements to" << folder;
        } else {
            liveHeadsRecord.reset();
            livePlacedRecord.reset();
        }
    }
    liveRoom->show(options.liveRoom);
}

void XrCompositor::Impl::stopLiveRoom()
{
    if (!liveRoom) {
        return;
    }
    // Its source stops on its own thread (it may tell a camera over the network): the frame loop goes on.
    std::thread([source = std::move(liveRoom)]() mutable {
        source.reset();
    }).detach();
    destroyLayer(kLiveRoomLayer);
    liveQuad.reset();
    if (liveSurrounding) {
        liveSurrounding->image.wait();
        liveSurrounding.reset();
    }
    destroyLayer(kLiveSurroundLayer);
    liveCaptureCamera.reset();
    liveSurroundPose.reset();
    if (liveMeasuring.valid()) {
        liveMeasuring.wait();
        liveMeasuring = {};
    }
    if (liveMeasureDirty) {
        saveLiveMeasures();
    }
    liveMotion.clear();
    liveHeadsRecord.reset();
    livePlacedRecord.reset();
}

QString XrCompositor::Impl::liveMeasuresFile() const
{
    return options.stateFile.isEmpty() ? QString() : QFileInfo(options.stateFile).dir().filePath(QStringLiteral("live-room-calibration.json"));
}

void XrCompositor::Impl::loadLiveMeasures()
{
    QFile file(liveMeasuresFile());
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    // Version 3: settled measures only (earlier versions kept measures still moving).
    const QJsonObject saved = QJsonDocument::fromJson(file.readAll()).object();
    if (saved.value(QStringLiteral("version")).toInt() != 3) {
        return;
    }
    const QJsonObject cameras = saved.value(QStringLiteral("cameras")).toObject();
    for (auto it = cameras.begin(); it != cameras.end(); ++it) {
        const QJsonObject m = it.value().toObject();
        LiveMeasure measure{float(m.value(QStringLiteral("timingMs")).toDouble()), float(m.value(QStringLiteral("lensDegrees")).toDouble()),
                            float(m.value(QStringLiteral("fit")).toDouble()), m.value(QStringLiteral("samples")).toInt(),
                            QDateTime::fromString(m.value(QStringLiteral("measured")).toString(), Qt::ISODate)};
        // Stamped frames' timing (what is left around their stamps) is measured again each session: a camera's stamps
        // change with its software (a camera's first ones were found 69 ms late, and a kept measure would have stayed
        // after they were put right), and it settles in about 20 s of head turns.
        if (it.key().endsWith(QLatin1String("/stamped"))) {
            continue;
        }
        if (measure.samples > 0 && measure.fovDegrees >= kLiveLensLeast && measure.fovDegrees <= kLiveLensMost && measure.fit > 0.0f) {
            liveMeasured[it.key()] = measure;
            qCInfo(lcXr).noquote() << QStringLiteral("live room %1: as measured before: lens %2 degrees across, timing offset %3 ms")
                                          .arg(it.key())
                                          .arg(double(measure.fovDegrees), 0, 'f', 1)
                                          .arg(double(measure.delayMs), 0, 'f', 0);
        }
    }
}

void XrCompositor::Impl::saveLiveMeasures()
{
    liveMeasureDirty = false;
    liveMeasureSaved = Clock::now();
    const QString path = liveMeasuresFile();
    if (path.isEmpty()) {
        return;
    }
    QJsonObject cameras;
    for (const auto &[key, m] : liveMeasured) {
        cameras.insert(key, QJsonObject{{QStringLiteral("timingMs"), std::round(m.delayMs * 10.0) / 10.0},
                                        {QStringLiteral("lensDegrees"), std::round(m.fovDegrees * 10.0) / 10.0},
                                        {QStringLiteral("fit"), std::round(m.fit * 1000.0) / 1000.0},
                                        {QStringLiteral("samples"), m.samples},
                                        {QStringLiteral("measured"), (m.when.isValid() ? m.when : QDateTime::currentDateTime()).toString(Qt::ISODate)}});
    }
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        file.write(QJsonDocument(QJsonObject{{QStringLiteral("version"), 3}, {QStringLiteral("cameras"), cameras}}).toJson());
        file.commit();
    }
}

void XrCompositor::Impl::measureLiveRoom()
{
    using namespace std::chrono_literals;
    const auto now = Clock::now();
    if (liveMeasuring.valid() && liveMeasuring.wait_for(0s) == std::future_status::ready) {
        const std::optional<Spatial::LiveCalibration> result = liveMeasuring.get();
        const float fov = result && liveMotionWidth > 0 ? Spatial::fovDegreesFor(result->pixelsPerRadian, liveMotionWidth) : 0.0f;
        // Only from enough motion, well explained, and a lens a camera can have (the first measures of a session, from
        // a few turns, were far off: 163 degrees); the median of the last good ones, so one stray does not move it.
        if (result && result->fit >= 0.85f && fov >= kLiveLensLeast && fov <= kLiveLensMost) {
            liveRecent.push_back({result->delayMs, fov, result->fit, result->samples});
            while (liveRecent.size() > 7) {
                liveRecent.pop_front();
            }
        }
        if (liveRecent.size() >= 5 && !liveMeasured.count(liveMeasuringKey)) {
            const auto spread = [&](float LiveMeasure::*field) {
                const auto [least, most] = std::minmax_element(liveRecent.end() - 5, liveRecent.end(), [&](const LiveMeasure &a, const LiveMeasure &b) {
                    return a.*field < b.*field;
                });
                return (*most).*field - (*least).*field;
            };
            const auto median = [&](float LiveMeasure::*field) {
                std::vector<float> values;
                for (auto r = liveRecent.end() - 5; r != liveRecent.end(); ++r) {
                    values.push_back((*r).*field);
                }
                std::nth_element(values.begin(), values.begin() + 2, values.end());
                return values[2];
            };
            if ((liveLens || spread(&LiveMeasure::fovDegrees) <= 4.0f) && spread(&LiveMeasure::delayMs) <= 20.0f) {
                LiveMeasure &m = liveMeasured[liveMeasuringKey];
                m = {median(&LiveMeasure::delayMs), liveLens.value_or(median(&LiveMeasure::fovDegrees)), liveRecent.back().fit, liveRecent.back().samples,
                     QDateTime::currentDateTime()};
                liveMeasureDirty = true;
                qCInfo(lcXr).noquote() << QStringLiteral("live room %1 measured from the head's turns, settled: lens %2 degrees across, timing offset %3 ms "
                                                         "(median of five that agree; the last explained %4 % of the motion by %5 frames)")
                                              .arg(liveMeasuringKey)
                                              .arg(double(m.fovDegrees), 0, 'f', 1)
                                              .arg(double(m.delayMs), 0, 'f', 0)
                                              .arg(int(std::lround(m.fit * 100.0f)))
                                              .arg(m.samples);
                if (!liveMeasureSaid) {
                    liveMeasureSaid = true;
                    showHint(QStringLiteral("Room"),
                             liveLens ? QStringLiteral("Camera's timing measured from your head's turns.")
                                      : QStringLiteral("Camera measured from your head's turns: its lens sees %1° across.").arg(int(std::lround(m.fovDegrees))),
                             6);
                }
            }
        }
    }
    if (liveMeasureDirty && now - liveMeasureSaved >= 10s) {
        saveLiveMeasures();
    }
    if (!liveMeasuring.valid() && now - liveMeasuredAt >= 2s && liveMotion.size() >= 40 && !liveMeasured.count(liveMotionKey)) {
        liveMeasuredAt = now;
        liveMeasuringKey = liveMotionKey;
        // Stamped frames: what is left of their age around 0 (the stamp's own error, the readout; a camera's first
        // stamps were found 69 ms late), finer; else their whole age since they were taken.
        liveMeasuring = std::async(std::launch::async, [samples = liveMotion, heads = liveHeads, captured = liveMotionCaptured] {
            return captured ? Spatial::calibrateLiveView(samples, heads, std::chrono::milliseconds(120), std::chrono::milliseconds(2), 200, 0.85f,
                                                         std::chrono::milliseconds(-120))
                            : Spatial::calibrateLiveView(samples, heads, std::chrono::milliseconds(300), std::chrono::milliseconds(5), 200, 0.85f);
        });
    }
}

void XrCompositor::Impl::applySettings(const XrCompositor::LiveSettings &settings)
{
    const bool themeChanged = settings.frameTheme != options.frameTheme;
    options.frameTheme = settings.frameTheme;
    options.keyboardShowOnTextField = settings.keyboardShowOnTextField;
    options.roomBrightness = std::clamp(settings.roomBrightness, 0.2f, 1.0f);
    options.cinemaRoomLight = std::clamp(settings.cinemaRoomLight, 0.0f, 1.0f);
    options.roomTurnDegrees = std::clamp(settings.roomTurnDegrees, -180.0f, 180.0f);
    if (settings.pointerColour != options.pointerColour) {
        options.pointerColour = settings.pointerColour;
        pendingArt[kCursorLayer] = rgbaBuffer(cursorPixels(kCursorSize, options.pointerColour), kCursorSize, kCursorSize, kCursorSize * 4);
        pendingArt[kBeamLayer] = rgbaBuffer(beamPixels(kBeamWidth, kBeamHeight, options.pointerColour), kBeamWidth, kBeamHeight, kBeamWidth * 4);
    }
    options.pointerWidth = std::clamp(settings.pointerWidth, 0.002f, 0.02f);
    options.pointerHideSeconds = std::max(0, settings.pointerHideSeconds);
    options.use24Hour = settings.use24Hour;
    options.windowCurve = std::clamp(settings.windowCurve, 0.0f, 1.0f);
    layout.setArrangementCurve(options.windowCurve);
    options.buttons = settings.buttons;
    if (settings.video3dReady != options.video3dReady) {
        qCInfo(lcXr).noquote() << "3D video:" << (settings.video3dReady ? QStringLiteral("set up, windows' menus offer 3D") : QStringLiteral("not set up: ") + settings.video3dNeed);
    }
    if (settings.video3dReady && (settings.video3dCardPci != options.video3dCardPci || settings.video3dRuntime != options.video3dRuntime)) {
        qCInfo(lcXr).noquote() << "3D video: the depth model on" << (settings.video3dCardName.isEmpty() ? QStringLiteral("the headset's card") : settings.video3dCardName)
                               << (settings.video3dCardPci.isEmpty() ? QString() : QStringLiteral("(%1)").arg(settings.video3dCardPci)) << "through"
                               << settings.video3dRuntime;
    }
    options.video3dReady = settings.video3dReady;
    options.video3dNeed = settings.video3dNeed;
    options.video3dNeedHow = settings.video3dNeedHow;
    options.video3dRuntime = settings.video3dRuntime;
    options.video3dModel = settings.video3dModel;
    options.video3dCardPci = settings.video3dCardPci;
    options.video3dCardName = settings.video3dCardName;
    if (settings.video3dStrength != options.video3dStrength) {
        qCInfo(lcXr).noquote() << "3D video: depth" << QString::number(settings.video3dStrength * 100.0f, 'f', 2) << "% of the picture's width";
    }
    options.video3dStrength = settings.video3dStrength;
    if (settings.video3dRounder != options.video3dRounder) {
        qCInfo(lcXr).noquote() << "3D video: look" << (settings.video3dRounder ? "rounder" : "classic");
    }
    options.video3dRounder = settings.video3dRounder;
    Spatial::menuHas3d = video3dPipelines; // 3D films need no setup: the button is there whenever 3D can be shown
    if (themeChanged) {
        // Every piece of art again, in the new style.
        for (auto &[id, c] : chrome) {
            c.menuArt.reset();
            c.labelArt.clear();
            c.statsArt.clear();
            c.aspectArt.reset();
            c.topArt.reset();
            c.sideArt.reset();
            c.bottomArt.reset();
        }
        dockArt.reset();
        dockBarArt.reset();
        noteCardArt.reset();
        noteListArt.reset();
        dragArt = false;
        keyboardArt.reset();
        keyboardBarArt.reset();
        launcherArtPage = -1;
        homePlateArt = -1;
        paintArt(kKeyHoverLayer, &FrameArt::keyHighlight, false, options.frameTheme);
        paintArt(kKeyPressLayer, &FrameArt::keyHighlight, true, options.frameTheme);
    }
    if (settings.environment != options.environment) {
        options.environment = settings.environment;
        if (options.environment.isEmpty() || isLiveRoom(options.environment)) {
            retireEnvironmentJob();
            destroyLayer(kEnvironmentLayer); // no room: black
            pendingRoomScene.reset();
            roomSceneChanged = true;
        } else {
            auto job = std::make_shared<EnvironmentJob>();
            job->thread = std::thread([job = job.get(), path = options.environment, angle = options.environmentAngle, equirect = equirectLayers] {
                pthread_setname_np(pthread_self(), "rh-room");
                bool panorama = false;
                RoomImage room = roomFromFile(path, angle, equirect, panorama);
                std::lock_guard lock(job->mutex);
                job->room = std::move(room);
                job->panorama = panorama;
                job->done = true;
                job->finished = true;
            });
            retireEnvironmentJob();
            environmentJob = job;
        }
    }
    if (settings.liveRoom != options.liveRoom) {
        options.liveRoom = settings.liveRoom;
        if (const QJsonValue again = options.liveRoom.value(QStringLiteral("measureAgain")); !again.isUndefined() && again != liveMeasureAgain) {
            // Settings' Measure again: what was measured of the camera dropped, measured anew.
            liveMeasureAgain = again;
            liveMeasured.clear();
            liveRecent.clear();
            liveMotion.clear();
            liveMeasureSaid = false;
            liveMeasuringWanted = true;
            if (liveRoom) {
                liveRoom->setMeasuring(true);
            }
            saveLiveMeasures();
            qCInfo(lcXr) << "live room: measuring the camera again (Settings)";
        }
        if (liveRoom) {
            liveRoom->show(options.liveRoom);
        }
    }
    qCInfo(lcXr).noquote() << QStringLiteral("settings: frames %1, keyboard %2, room %3 at %4 % (%6 % in cinema, turned %7 degrees), clock %5")
                                  .arg(options.frameTheme == FrameArt::Theme::Light ? QStringLiteral("light") : QStringLiteral("dark"))
                                  .arg(options.keyboardShowOnTextField ? QStringLiteral("by itself") : QStringLiteral("from the dock"))
                                  .arg(options.environment.isEmpty() ? QStringLiteral("none") : options.environment)
                                  .arg(int(std::lround(options.roomBrightness * 100.0f)))
                                  .arg(options.use24Hour ? QStringLiteral("24 h") : QStringLiteral("12 h"))
                                  .arg(int(std::lround(options.cinemaRoomLight * 100.0f)))
                                  .arg(int(std::lround(options.roomTurnDegrees)));
}

void XrCompositor::Impl::uploadVisuals(LayerBridge::Frame &frame)
{
    if (!environmentImage.isNull()) {
        pendingRoomScene = environmentImage.scene;
        roomSceneChanged = true;
        frame.buffers[kEnvironmentLayer] = roomBuffer(environmentImage);
        environmentImage = RoomImage();
    }
    frame.buffers[kFocusDotLayer] = imageBuffer(FrameArt::focusDot());
    frame.buffers[kKeyHoverLayer] = imageBuffer(FrameArt::keyHighlight(false, options.frameTheme));
    frame.buffers[kKeyPressLayer] = imageBuffer(FrameArt::keyHighlight(true, options.frameTheme));
    frame.buffers[kCursorLayer] = rgbaBuffer(cursorPixels(kCursorSize, options.pointerColour), kCursorSize, kCursorSize, kCursorSize * 4);
    frame.buffers[kBeamLayer] = rgbaBuffer(beamPixels(kBeamWidth, kBeamHeight, options.pointerColour), kBeamWidth, kBeamHeight, kBeamWidth * 4);
    visualsUploaded = true;
}

XrCompositor::XrCompositor(LayerBridge &bridge, const Options &options)
    : m_bridge(bridge)
    , m_options(options)
    , m_impl(std::make_unique<Impl>())
{
    m_impl->options = options;
    m_impl->layout = Spatial::SpatialLayout({options.pixelsPerMeter, options.distance, options.height, options.gapDegrees});
    m_impl->layout.setArrangementCurve(options.windowCurve);
}

XrCompositor::~XrCompositor()
{
    stop();
}

void XrCompositor::start()
{
    // Again after a stop (SteamVR had the headset): a new session from the saved places.
    m_stop = false;
    m_thread = std::thread([this] {
        run();
    });
}

void XrCompositor::applySettings(const LiveSettings &settings)
{
    std::lock_guard lock(m_settingsMutex);
    m_pendingSettings = settings;
}

void XrCompositor::stop()
{
    m_stop = true;
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

void XrCompositor::run()
{
    pthread_setname_np(pthread_self(), "rh-frame"); // (top and nvtop name it)
    if (!m_impl->init()) {
        qCWarning(lcXr) << "XR not started: windows stay in the flat view only";
        m_impl->shutdown();
        return;
    }
    if (const std::shared_ptr<Importer> importer = m_impl->importer) {
        m_bridge.setImportRequest([importer](const BufferHandoff &buffer) {
            importer->request(buffer);
        });
    }
    bool exit = false;
    bool exitRequested = false;
    bool unworn = false; //!< closing: started because the headset was picked up, never put on (Impl::pickedUpUnworn)
    Clock::time_point deadline;
    m_impl->bindingRecorded = m_bindingRecorded;
    while (!exit) {
        if (const int command = m_recordCommand.exchange(0)) {
            m_impl->recordCommand = command;
        }
        if (m_lensTestCommand.exchange(false)) {
            m_impl->lensTestCommand = true;
        }
        m_impl->pollEvents(exit);
        if (!exitRequested && !unworn && m_impl->pickedUpUnworn()) {
            qCInfo(lcXr) << "started because the headset was picked up, and it was not put on in" << Impl::kPickedUpWait.count() << "s: Rift Home closes";
            unworn = true;
            m_stop = true;
        }
        if (m_stop && !exitRequested) {
            exitRequested = true;
            deadline = Clock::now() + std::chrono::seconds(3);
            if (m_impl->running) {
                xrRequestExitSession(m_impl->session);
            } else {
                break;
            }
        }
        if (exitRequested && Clock::now() > deadline) {
            qCWarning(lcXr) << "the session did not end in 3 s";
            break;
        }
        std::optional<LiveSettings> settings;
        {
            std::lock_guard lock(m_settingsMutex);
            settings.swap(m_pendingSettings);
        }
        if (settings) {
            m_impl->applySettings(*settings);
            m_options = m_impl->options;
        }
        if (m_impl->running) {
            m_impl->frame(m_bridge, m_options);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    m_bridge.setImportRequest({}); // no more asks from the Wayland thread (one running now is waited for)
    m_impl->shutdown();
    qCInfo(lcXr) << "XR session ended";
    if (unworn && m_runtimeClosed) {
        m_runtimeClosed(); // (Rift Home quits as when the runtime ends the session)
    } else if (!exitRequested && m_runtimeClosed) {
        qCInfo(lcXr) << "the runtime ended the session (closed from the Rift panel, or gone): Rift Home quits";
        m_runtimeClosed();
    }
}

} // namespace RiftHome::Xr
