#include "stereo.h"
#include "amd_framegen_probe.h"
#include "debug_keys.h"
#include "dx12_blit.h"
#include "frame_probe.h"
#include "game_res.h"
#include "hud.h"
#include "reshade_addon.h"
#include "replay_stereo.h"
#include "vr_backend.h"
#include "overlay_layers.h"
#include "overlay_text.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include "config.h"
#include "log.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace ervr {
namespace {

std::mutex     g_mtx;          // serialises present against device-loss teardown
Dx12Blitter    g_blit;
Dx12Blitter    g_desktopBlit;
ID3D12Resource* g_desktopEye = nullptr;
bool           g_desktopEyeReady = false;
bool           g_bound = false;
ID3D12Device*  g_boundDevice = nullptr;

std::atomic<long>  g_frames{0}, g_submitFails{0}, g_blitFails{0}, g_stereoFrames{0};
std::atomic<uint64_t> g_freshStereoSubmits{0};
std::atomic<uint64_t> g_desktopPresents{0};
std::atomic<long>  g_eyeBlits[2]{};   // successful per-eye blits (L, R)
std::atomic<long>  g_eyeDesync{0};    // report popped with the wrong eye for the pass
std::atomic<long>  g_hudFrames{0};    // HUD layers submitted since the last read
std::atomic<long>  g_monoStalls{0};   // presents that fell back because pass 2 stopped
bool               g_pumpStalled = false;   // render thread only; drives the log line
std::atomic<float> g_lastSubmitMs{0.f};
std::atomic<int>   g_mode{(int)StereoMode::Off};
std::atomic<float> g_cropU{1.f}, g_cropV{1.f};
std::atomic<float> g_hmdFrameAspect{0.f};   // StereoHmdFrameAspect

// xrWaitFrame runs on the game's own frame thread (inside a Present, inside pass 2 under
// PresentLag=1), so every millisecond the runtime holds it is a millisecond of the stereo
// loop. Summed per heartbeat, with the headset refresh it is pacing against.
std::atomic<long long> g_waitUs{0}, g_waitMaxUs{0};
std::atomic<long>      g_waitN{0};
std::atomic<long long> g_displayPeriodNs{0};

bool WaitBegin(IVRBackend* vr, VRFrameInfo& fi) {
    if (!vr->WaitBeginFrame(fi)) return false;
    const long long us = (long long)(fi.waitMs * 1000.f);
    g_waitUs.fetch_add(us, std::memory_order_relaxed);
    if (us > g_waitMaxUs.load(std::memory_order_relaxed)) g_waitMaxUs.store(us, std::memory_order_relaxed);
    g_waitN.fetch_add(1, std::memory_order_relaxed);
    if (fi.displayPeriodNs > 0) g_displayPeriodNs.store(fi.displayPeriodNs, std::memory_order_relaxed);
    return true;
}

// ---- the baton ---------------------------------------------------------------------
std::mutex        g_batonMtx;
bool              g_reqActive = false;
uint64_t          g_reqPair = 0;
Vec3              g_reqOffset[2];    // game convention, world-scaled
Quat              g_reqRot[2];
float             g_reqFovWrite = 0; // radians, already in Cam_Fov's own axis
int               g_nextEye = 0;     // toggled by the GAME thread, so alternation is exactly
                                     // one eye per game frame however the threads are phased
uint64_t          g_lastReportTick = 0;
uint64_t          g_firstReplayReport = 0; // minimum pair accepted after a headset wake
std::atomic<uint64_t> g_replayWakeSerial{0};

// Reports come back through a FIFO, not a single slot. ELDEN RING's game thread runs ahead
// of present by a frame or more, so "the newest report" is not the frame being presented -
// reading it would put left-eye images into the right eye's swapchain, every frame, forever.
// A queue keeps frames in the order they were rendered, which is the order they present in.
constexpr int kRepQ = 4;
StereoEyeReport g_repQ[kRepQ];
int  g_repHead = 0, g_repCount = 0;
// Highest pair already POPPED, per eye. UpdateCamera reports on every call - more than once
// per pass, and pass 2's re-assert calls report the frame's eye-0 latch again - so a repeat
// of a pair whose report was already consumed is routine. The in-queue dedupe cannot see
// those: they re-enter an emptier queue as ghosts, sit in front of every later pop, and the
// popped-in-order model then serves each image a one-frame-stale pose. Measured 19:44
// session: the late eye-0 repeat raced pass 2's present ~50/50 (desync == blits/2), the
// left eye alternated fresh/stale poses, felt as head-motion skew + stereo/flat pulsing.
uint64_t g_lastPopped[2] = {0, 0};
bool     g_lastPoppedValid[2] = {false, false};
std::atomic<long> g_lateDrops{0};   // reports dropped by the watermark (visible in the hb)

// Eye geometry as located for each pair, kept in a small ring so a game frame that lands a
// frame or two late is still matched with the geometry it was actually told to use.
constexpr int kPairRing = 8;
VREyeView g_pairViews[kPairRing][2]{};

// Poses/FOVs each eye's CURRENT swapchain content was rendered with. OpenXR keeps the last
// released image of a swapchain alive, so alternate-eye submits a fresh image for one eye
// and the previous one for the other - which is exactly what these echo. Render thread only.
VREyeView g_submit[2]{};
bool      g_submitValid[2]{};

// Full stereo: the XR frame opened at pass 1's present, closed at pass 2's. Same thread as
// every present (the main-loop thread), so plain bools are fine.
bool        g_frameOpen = false;
VRFrameInfo g_openFi;
// When the last pass-2 present arrived. The frame pump only runs a second pass on frames
// where the game stashed a second-eye camera, and a full-screen menu stops it doing that -
// so pass 2 simply stops coming. The closing branch below used to wait for it forever,
// submitting NOTHING in the meantime, which the compositor answers by reprojecting the last
// frame: a frozen world and no menu, for as long as the menu is open. This is how it
// notices instead.
ULONGLONG   g_lastOpenTick = 0;
constexpr ULONGLONG kPumpStallMs = 120;   // ~7 pairs at 60 Hz; well past a dropped frame

double NowMs() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

StereoMode ParseMode(const std::string& s) {
    if (s == "off") return StereoMode::Off;
    if (s == "debugalt") return StereoMode::DebugAlt;
    if (s == "full") return StereoMode::Full;
    if (s == "replay") return StereoMode::Replay;
    return StereoMode::Cinema;   // "cinema", "auto", anything else
}

// VR (right-handed, -Z forward) -> game (left-handed, +Z forward): mirror Z. Same mapping
// game_er.cpp uses; it is its own inverse.
Vec3 ToGame(const Vec3& v) { return {v.x, v.y, -v.z}; }
Quat ToGame(const Quat& q) { return {-q.x, -q.y, q.z, q.w}; }

// The rectangle of the game's image that matches the runtime's per-eye frustum.
//
// The game renders one symmetric frustum at the window's aspect. The headset wants an
// asymmetric, roughly square one. As long as the game's frustum is the WIDER of the two in
// every direction, the headset's frustum is just a sub-rectangle of the rendered image - so
// we crop to it and submit the exact asymmetric FOV. No projection-matrix patching, no
// aspect-ratio patching of the game, and correct by construction.
struct Crop {
    float su = 1, sv = 1, ou = 0, ov = 0;
    VRFov fov;
};
// The vertical FOV the game has to render so that ONE image contains a whole eye's field of
// view, at the render target's aspect. Derived from the runtime rather than configured: the
// headset is the only thing that knows what it needs, and on a Quest 3 it is ~110 deg
// vertical - two and a half times ELDEN RING's own 43, which is why the un-widened image
// looked like a small screen floating in the middle of the view.
// The height Cam_Fov actually spans, in pixels: the height a 16:9 frame of the CURRENT
// WIDTH would have. The game keeps the horizontal extent at tan(fov/2) x 16/9 whatever the
// buffer's shape and lets the vertical follow the buffer at square pixels. Measured
// 2026-11-03 in-headset from ReShade back-buffer shots of one view at the same written fov:
// a 2736x2832 frame held the world at 0.73-0.74x the 3712x2088 frame's scale (sx == sy,
// NCC 0.96) - this model predicts 0.737, "current height" predicted 1.356. On a 16:9 frame
// the two rules are the same number, which is why every 16:9 measurement (the 2026-08-23
// pitch probe that retired the boot-height rule included) agreed with "current height", and
// why every eye-shaped frame since August was mis-scaled: its crops claimed less angle than
// the image held, so the world showed at ~0.54x - small, and wrong against head motion.
// WRITING Cam_Fov still rebuilds against the CURRENT viewport; only the axis was wrong.
// [VR] GameRasterRefHeight: 0 = auto (width x 9/16), >0 = explicit override for experiments.
float RasterRefHeight(const Dx12Frame& f) {
    const float o = Cfg().vrGameRasterRefHeight;
    if (o > 0.f) return std::fmin(o, (float)f.height);
    return (float)f.width * 9.f / 16.f;
}

// Half-tangents of the frame's true raster frustum for a given Cam_Fov value.
struct FrameTans { float th, tv; };
FrameTans TrueFrameTans(float fovY, const Dx12Frame& f) {
    const float perPx = std::tan(fovY * 0.5f) / std::fmax(RasterRefHeight(f), 16.f);
    return {perPx * (float)f.width, perPx * (float)f.height};
}

// Smallest Cam_Fov whose frame still contains a whole eye's field of view. With the
// reference-height model this is where the oversize frame pays off: the window supplies
// the coverage, so the fov only has to supply DENSITY - on a frame taller than its boot
// height this comes out far NARROWER than the eye (64 deg for 110), and every extra pixel
// row becomes sharpness instead of cropped-away periphery.
float RequiredFovY(const VREyeView rel[2], const Dx12Frame& f) {
    float tv = 0.f, th = 0.f;
    for (int i = 0; i < 2; ++i) {
        tv = std::fmax(tv, std::fmax(std::fabs(std::tan(rel[i].fov.angleUp)),
                                     std::fabs(std::tan(rel[i].fov.angleDown))));
        th = std::fmax(th, std::fmax(std::fabs(std::tan(rel[i].fov.angleLeft)),
                                     std::fabs(std::tan(rel[i].fov.angleRight))));
    }
    const float ref = RasterRefHeight(f);
    const float t = std::fmax(tv * ref / std::fmax((float)f.height, 16.f),
                              th * ref / std::fmax((float)f.width, 16.f)) * 1.02f;   // 2% edge margin
    return 2.f * std::atan(std::fmin(t, 8.f));
}

Crop MakeCrop(const FrameTans& ft, const VRFov& want) {
    const float tanV = ft.tv;
    const float tanH = ft.th;
    // Clamp the request to what the game actually rendered. When the game's frustum is the
    // narrower one we submit the narrower FOV rather than stretching to fill: a correct
    // tunnel-vision image beats a warped full-width one, and the log says so.
    const float l = std::fmax(std::tan(want.angleLeft),  -tanH);
    const float r = std::fmin(std::tan(want.angleRight),  tanH);
    const float u = std::fmin(std::tan(want.angleUp),     tanV);
    const float d = std::fmax(std::tan(want.angleDown),  -tanV);
    const float u0 = 0.5f + 0.5f * l / tanH, u1 = 0.5f + 0.5f * r / tanH;
    const float v0 = 0.5f - 0.5f * u / tanV, v1 = 0.5f - 0.5f * d / tanV;
    Crop c;
    c.ou = u0; c.su = u1 - u0;
    c.ov = v0; c.sv = v1 - v0;
    c.fov = {std::atan(l), std::atan(r), std::atan(u), std::atan(d)};
    return c;
}


// The crop on whole source pixels, exactly as many as the eye image holds (over RenderScale).
// MakeCrop's rectangle sits at a fractional offset and the swapchain is only rebuilt on a >3%
// size change, so the old blit stretched a crop a pixel or two off the image's size from a
// sub-pixel start: every eye pixel was a bilinear mix of two source pixels, its phase drifting
// across the image - a blur on exactly the finest detail the frame held. On texel boundaries
// at 1:1, each eye pixel samples one texel centre: a copy. The FOV is re-derived from the
// snapped edges, so what is submitted is still exactly what the image shows.
Crop SnapCropToPixels(const Crop& c, const FrameTans& ft, uint32_t srcW, uint32_t srcH,
                      uint32_t dstW, uint32_t dstH, float ss) {
    auto axis = [ss](float o, uint32_t src, uint32_t dst, float& o2, float& s2) {
        const int n = std::max(1, std::min((int)src, (int)std::lround((float)dst / ss)));
        const int x0 = std::max(0, std::min((int)std::lround(o * (float)src), (int)src - n));
        o2 = (float)x0 / (float)src;
        s2 = (float)n / (float)src;
    };
    Crop p = c;
    axis(c.ou, srcW, dstW, p.ou, p.su);
    axis(c.ov, srcH, dstH, p.ov, p.sv);
    // MakeCrop's mapping run backwards: u = 0.5 + 0.5 tan/tanH, v = 0.5 - 0.5 tan/tanV.
    const float l = (2.f * p.ou - 1.f) * ft.th, r = (2.f * (p.ou + p.su) - 1.f) * ft.th;
    const float u = (1.f - 2.f * p.ov) * ft.tv, d = (1.f - 2.f * (p.ov + p.sv)) * ft.tv;
    p.fov = {std::atan(l), std::atan(r), std::atan(u), std::atan(d)};
    return p;
}

// Tear down GPU-side state. Caller holds g_mtx.
void ReleaseLocked() {
    AmdFrameGenProbeRelease();
    FramePumpSetGpuQueue(nullptr);
    g_desktopBlit.Release();
    if (g_desktopEye) { g_desktopEye->Release(); g_desktopEye = nullptr; }
    g_desktopEyeReady = false;
    g_blit.Release();
    OverlayLayersReleaseGpu();
    g_bound = false;
    g_boundDevice = nullptr;
    g_frameOpen = false;
    g_lastOpenTick = 0;
    std::lock_guard<std::mutex> b(g_batonMtx);
    g_reqActive = false;
    g_repHead = g_repCount = 0;
    g_firstReplayReport = 0;
}

} // namespace

void StereoInit() {
    g_mode.store((int)ParseMode(Cfg().vrStereoMode));
    LOGI("[stereo] mode %s", Cfg().vrStereoMode.c_str());
}

void StereoShutdown() {
    std::lock_guard<std::mutex> g(g_mtx);
    ReleaseLocked();
}

void StereoOnDeviceLost() {
    std::lock_guard<std::mutex> g(g_mtx);
    LOGI("[stereo] device/swapchain lost; releasing GPU state");
    ReleaseLocked();
}

void StereoOnSwapchainResize() {
    std::lock_guard<std::mutex> g(g_mtx);
    g_blit.WaitIdle();   // the quad swapchain is re-created lazily on the next present
}

// ---- baton, game-thread side --------------------------------------------------------
// The eye advances HERE, on the take, so it advances exactly once per game frame no matter
// how far ahead of present the game thread is running.
bool StereoTakeEyeRequest(StereoEyeRequest& out) {
    std::lock_guard<std::mutex> g(g_batonMtx);
    if (!g_reqActive) return false;
    out.eye = g_nextEye;
    out.offset = g_reqOffset[g_nextEye];
    out.rot = g_reqRot[g_nextEye];
    out.fovWrite = g_reqFovWrite;
    out.pair = g_reqPair;
    const StereoMode m = (StereoMode)g_mode.load(std::memory_order_relaxed);
    if (m == StereoMode::Full || m == StereoMode::Replay) {
        // Replay: the frame is drawn for the left eye; the right eye's offset rides along for the GPU patch.
        // Full mode: both eyes belong to THIS frame (left in the real pass, right written
        // for the draw-only second pass), so the eye does not alternate across frames.
        out.eye = 0;
        out.offset = g_reqOffset[0];
        out.rot = g_reqRot[0];
        out.haveOther = true;
        out.otherEye = 1;
        out.otherOffset = g_reqOffset[1];
        out.otherRot = g_reqRot[1];
    } else {
        out.haveOther = false;
        g_nextEye ^= 1;
    }
    return true;
}

// One-shot event trace, armed when stereo pairs (re)start flowing - NOT on report gaps:
// gap-arming spent the whole 48-event budget on mono-phase pushes (19:44 session) and the
// stereo window it existed for went untraced. The 19:44 trace it did capture named the
// bug anyway: every pair pushed twice for eye 0, ~10-16 ms apart - see g_lastPopped.
std::atomic<int> g_repTraceLeft{0};
void RepTrace(const char* what, int eye, uint64_t pair, const char* note) {
    int left = g_repTraceLeft.load(std::memory_order_relaxed);
    while (left > 0 && !g_repTraceLeft.compare_exchange_weak(left, left - 1)) {}
    if (left > 0)
        LOGI("[repq] %s e%d p%llu pass%d%s%s", what, eye, (unsigned long long)pair,
             FramePumpCurrentPass(), note[0] ? " " : "", note);
}

// Called from every UpdateCamera in the frame; they all carry the frame's latched pair, so
// repeats collapse onto one queue entry holding the last (latest) camera state. The check
// covers the WHOLE queue, not only the tail: a same-(pair,eye) report arriving after the
// other eye's was appended escaped the old tail-only coalescing and then sat permanently
// in front of the pops (one desync + one stale-eye submit per frame, measured 19:15).
void StereoReportEye(const StereoEyeReport& r) {
    std::lock_guard<std::mutex> g(g_batonMtx);
    if (g_mode.load(std::memory_order_relaxed) == static_cast<int>(StereoMode::Replay) &&
        r.pair < g_firstReplayReport) return;
    g_lastReportTick = GetTickCount64();
    const int e = r.eye & 1;
    if (g_lastPoppedValid[e] && r.pair <= g_lastPopped[e]) {
        if (g_lastPopped[e] - r.pair > 1000) {
            // Pair counter jumped far backwards: the backend restarted its frame counter
            // (pairs are otherwise monotonic). Forget the watermarks and re-learn.
            g_lastPoppedValid[0] = g_lastPoppedValid[1] = false;
        } else {
            // Late repeat of an already-consumed pair - its image is submitted and gone.
            g_lateDrops.fetch_add(1, std::memory_order_relaxed);
            RepTrace("push", r.eye, r.pair, "DROP-LATE");
            return;
        }
    }
    for (int i = 0; i < g_repCount; ++i) {
        StereoEyeReport& q = g_repQ[(g_repHead + i) % kRepQ];
        if (q.pair == r.pair && q.eye == r.eye) {
            q = r;
            if (i != g_repCount - 1) RepTrace("push", r.eye, r.pair, "REPLACED-DEEP");
            return;
        }
    }
    RepTrace("push", r.eye, r.pair, "");
    if (g_repCount == kRepQ) { g_repHead = (g_repHead + 1) % kRepQ; --g_repCount; }   // presenting has fallen behind
    g_repQ[(g_repHead + g_repCount) % kRepQ] = r;
    ++g_repCount;
}

// ---- shared pieces of the present path -----------------------------------------------

// Pops the oldest game-frame report, or resets everything when the game thread has gone
// quiet (menu, loading, no player) so we drop back to cinema instead of freezing stereo.
// True while the game thread is actively producing stereo reports (used to tell "mono
// frame" from "stereo pair in flight" without consuming anything from the queue).
bool ReportsLive() {
    std::lock_guard<std::mutex> b(g_batonMtx);
    return g_repCount > 0 && GetTickCount64() - g_lastReportTick <= 500;
}

// Throws away every queued report. Used when the pump stops: the game thread keeps
// reporting cameras even with no second pass, so the queue would otherwise stay
// permanently "live" and mis-phase the first pair after it resumes.
void ResetReports() {
    std::lock_guard<std::mutex> b(g_batonMtx);
    g_repHead = g_repCount = 0;
    g_submitValid[0] = g_submitValid[1] = false;
    g_lastPoppedValid[0] = g_lastPoppedValid[1] = false;
}

bool PopReport(StereoEyeReport& rep) {
    std::lock_guard<std::mutex> b(g_batonMtx);
    if (GetTickCount64() - g_lastReportTick > 500) {
        g_repHead = g_repCount = 0;
        g_submitValid[0] = g_submitValid[1] = false;
        g_lastPoppedValid[0] = g_lastPoppedValid[1] = false;
        return false;
    }
    if (g_repCount == 0) return false;
    rep = g_repQ[g_repHead];
    g_repHead = (g_repHead + 1) % kRepQ;
    --g_repCount;
    // Watermark under the SAME lock as the pop: any dequeue - take or discard - means this
    // (pair, eye) is spent, and a repeat push for it must bounce (see g_lastPopped).
    g_lastPopped[rep.eye & 1] = rep.pair;
    g_lastPoppedValid[rep.eye & 1] = true;
    return true;
}

// Pops the oldest report for `eye`, discarding mismatched reports queued ahead of it. A
// mismatch means the present/report phasing slipped (mode toggle mid-stream, a dropped
// pass); eating the stale head re-synchronises within a frame. The first PresentLag=1
// attempt refused mismatched heads instead - one bad pop put it into a mono path that
// consumed one report per frame while the game pushed two, and the queue never recovered
// (the observed permanent desync storm).
bool PopReportForEye(int eye, StereoEyeReport& rep) {
    for (int guard = 0; guard <= kRepQ; ++guard) {
        if (!PopReport(rep)) { RepTrace("pop ", eye, 0, "EMPTY"); return false; }
        if ((rep.eye & 1) == eye) { RepTrace("pop ", eye, rep.pair, "take"); return true; }
        g_eyeDesync.fetch_add(1, std::memory_order_relaxed);
        RepTrace("pop ", eye, rep.pair, "DISCARD-OTHER-EYE");
    }
    return false;
}

// [VR] AsyncSubmit: the XR thread's frame loop and what it submits. Declared here because the
// eye blit below takes the lock for the one step that can rebuild a swapchain the XR thread's
// xrEndFrame may be referencing.
struct AsyncSubmitState {
    std::mutex  mtx;          // the published layer and promotion to runtime-visible images
    std::condition_variable submitDone;
    bool submitting = false;  // a deferred submit is using the last released images
    bool promotionBlocked = false;  // at least one release failed; the old pair may have been partly replaced
    VRSubmitLayer layer;      // the newest finished content (a stereo pair, or the flat quad)
    bool        have = false;
    std::atomic<uint64_t> seq{0};
    std::atomic<bool>    running{false};
    std::atomic<int64_t> displayTime{0}, period{0};
    std::atomic<bool>    shouldRender{false};
    std::atomic<long>    fresh{0}, repeats{0};   // XR frames that showed a new pair / the previous one again
    std::atomic<uint64_t> shownSeq{0};           // the newest seq an xrEndFrame has carried
    HANDLE      shownEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);   // pulsed after each xrEndFrame
    uint64_t    pairIndex = 0;   // game thread only
    bool        held[2] = {};    // game thread only: an eye image acquired and blitted, not released yet

    // Deferred publishing (StereoMode=replay, the session on a submit queue of its own): a present's images are
    // written on the game's queue and published PENDING, with their releases held back; they are released - and
    // so become what xrEndFrame shows - only once the game queue's fence has passed them. The runtime then
    // never waits on game work: VDXR fences the bound queue at every xrEndFrame and makes its compositor wait
    // for it, and on the game's queue that was the replay plus whatever the game had queued since (2026-11-12:
    // the headset fell to 73 of 90 frames, xrEndFrame 3.9 ms). Promoted by whichever thread sees it finished.
    bool          deferred = false;
    VRSubmitLayer pending;
    bool          pendingHave = false;
    uint64_t      pendingFence = 0;
    ID3D12Fence*  fence = nullptr;
    uint64_t      fenceVal = 0;     // render thread only
    HANDLE        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);   // render thread only
    std::atomic<long> promotedByXr{0}, promotedByPresent{0}, retireWaits{0}, retireTimeouts{0};
    std::atomic<long long> retireWaitUs{0};
};
AsyncSubmitState g_async;
extern std::atomic<long> g_replayDropped, g_replayFlatSwitches;
bool AsyncActive() { return g_async.running.load(std::memory_order_acquire); }
bool AsyncPromoteLocked(IVRBackend* vr);

// Crops the back buffer to the runtime's per-eye frustum and blits it into that eye's
// swapchain image, echoing the pose/FOV the image was really rendered with into g_submit.
// `hold`: keep the image acquired (AsyncSubmit) - released with its pair's other eye, under
// the submit lock, so the XR thread never shows a left eye from one pair with the right from another.
struct EyeBlitTiming {
    double acquireMs = 0;
    double copySubmitMs = 0;
};

bool BlitEyeFromReport(IVRBackend* vr, const Dx12Frame& f, const BlitParams& bpBase,
                       const StereoEyeReport& rep, bool hold = false, EyeBlitTiming* timing = nullptr) {
    const VREyeView& want = g_pairViews[rep.pair % kPairRing][rep.eye & 1];
    if ((want.fov.angleRight - want.fov.angleLeft) < 0.01f) return false;
    if (rep.fovY <= 0.01f) return false;

    const int e = rep.eye & 1;
    const float aspect = f.height ? (float)f.width / (float)f.height : 1.777f;
    float fovY = rep.fovY;
    if (Cfg().vrFovAxis == "horizontal") fovY = 2.f * std::atan(std::tan(fovY * 0.5f) / aspect);
    const FrameTans ft = TrueFrameTans(fovY, f);
    const Crop cr = MakeCrop(ft, want.fov);
    g_cropU.store(cr.su, std::memory_order_relaxed);
    g_cropV.store(cr.sv, std::memory_order_relaxed);
    // Re-logged whenever the rendered FOV really moves, so the moment the widened Cam_Fov
    // takes effect is visible - and so is the case where the write did not stick, which
    // would otherwise look identical to a wrong FovAxis.
    static float s_loggedFov = 0.f;
    if (std::fabs(fovY - s_loggedFov) > 0.02f) {
        s_loggedFov = fovY;
        const float ipd = (want.pose.pos * 2.f).Length();
        LOGI("[stereo] game fov %.1f deg (%s axis, raw %.3f rad), frame %ux%u ref height "
             "%.0f (true extents H%.0f V%.0f deg), ipd %.1f mm; runtime wants L%.1f R%.1f "
             "U%.1f D%.1f deg -> crop %.0f%%x%.0f%% = %.0fx%.0f px per eye%s",
             Rad2Deg(fovY), Cfg().vrFovAxis.c_str(), rep.fovY, f.width, f.height,
             RasterRefHeight(f),
             Rad2Deg(std::atan(ft.th)) * 2.f,
             Rad2Deg(std::atan(ft.tv)) * 2.f, ipd * 1000.f,
             Rad2Deg(want.fov.angleLeft), Rad2Deg(want.fov.angleRight),
             Rad2Deg(want.fov.angleUp), Rad2Deg(want.fov.angleDown),
             cr.su * 100.f, cr.sv * 100.f,
             cr.su * f.width, cr.sv * f.height,
             (cr.su > 0.995f && cr.sv > 0.995f)
                 ? " -- CLAMPED: the game's frustum is narrower than the headset's; either "
                   "the Cam_Fov write is not reaching the renderer or the ref height is wrong"
                 : "");
    }

    // Size the eye images to the pixels we can actually deliver. Asking for the runtime's
    // recommendation (3072x3264 on a Quest 3) would upscale a ~1100x1440 crop and pay full
    // fill-rate for pixels carrying no extra information.
    const float ss = Clamp(Cfg().vrRenderScale, 0.3f, 2.0f);
    if (!hold) {
        vr->EnsureEyeSwapchains((uint32_t)(cr.su * f.width * ss), (uint32_t)(cr.sv * f.height * ss));
    } else if (!g_async.held[0] && !g_async.held[1]) {
        // A rebuild destroys both eyes' swapchains: only at a pair's first eye, never with an image held,
        // and under the lock so it cannot land inside the XR thread's xrEndFrame.
        std::lock_guard<std::mutex> g(g_async.mtx);
        vr->EnsureEyeSwapchains((uint32_t)(cr.su * f.width * ss), (uint32_t)(cr.sv * f.height * ss));
    }

    bool ok = false;
    const double acquireStart = timing ? NowMs() : 0;
    ID3D12Resource* dst = vr->AcquireEyeImage((VREye)e);
    if (timing) timing->acquireMs = NowMs() - acquireStart;
    if (dst) {
        const D3D12_RESOURCE_DESC dd = dst->GetDesc();
        const Crop px = SnapCropToPixels(cr, ft, f.width, f.height, (uint32_t)dd.Width, dd.Height, ss);
        BlitParams ep = bpBase;
        ep.uvScaleX = px.su; ep.uvOffsetX = px.ou;
        ep.uvScaleY = px.sv; ep.uvOffsetY = px.ov;
        ep.dstFormat = vr->EyeFormat();
        const double copyStart = timing ? NowMs() : 0;
        const bool copied = g_blit.Copy(f.queue, f.backBuffer, D3D12_RESOURCE_STATE_PRESENT,
                                        dst, D3D12_RESOURCE_STATE_RENDER_TARGET, ep);
        if (timing) timing->copySubmitMs = NowMs() - copyStart;
        if (!copied) g_blitFails.fetch_add(1, std::memory_order_relaxed);
        else {
            g_submit[e].pose.pos = rep.headPos + rep.headRot.Rotate(want.pose.pos);
            g_submit[e].pose.rot = (rep.headRot * want.pose.rot).Normalized();
            g_submit[e].fov = px.fov;
            g_submitValid[e] = true;
            g_eyeBlits[e].fetch_add(1, std::memory_order_relaxed);
            ok = true;
        }
        if (hold && ok) g_async.held[e] = true;
        else vr->ReleaseEyeImage((VREye)e);
    } else {
        g_blitFails.fetch_add(1, std::memory_order_relaxed);
    }
    return ok;
}

// Locates this frame's eye geometry and publishes the request the game thread will latch:
// eye offsets in game convention, the Cam_Fov value that makes one image contain a whole
// eye, and the pair index that ties reports back to this geometry.
void PublishEyeRequest(IVRBackend* vr, const Dx12Frame& f, const VRFrameInfo& fi) {
    VREyeView rel[2];
    if (!vr->LocateEyeOffsets(fi.displayTimeNs, rel)) return;
    {
        double l = 0, r = 0, u = 0, d = 0;   // widest half-tangent of either eye, per side
        for (int i = 0; i < 2; ++i) {
            l = std::fmax(l, std::fabs(std::tan(rel[i].fov.angleLeft)));
            r = std::fmax(r, std::fabs(std::tan(rel[i].fov.angleRight)));
            u = std::fmax(u, std::fabs(std::tan(rel[i].fov.angleUp)));
            d = std::fmax(d, std::fabs(std::tan(rel[i].fov.angleDown)));
        }
        g_hmdFrameAspect.store((float)FrameAspectForFov(l, r, u, d), std::memory_order_relaxed);
    }
    float fovWrite = RequiredFovY(rel, f);
    // FovAxis=horizontal: same reference-height frustum, the field just names the other
    // axis - the ratio between the two is width/height whatever the reference is.
    const float aspect = f.height ? (float)f.width / (float)f.height : 1.777f;
    if (Cfg().vrFovAxis == "horizontal") fovWrite = 2.f * std::atan(std::tan(fovWrite * 0.5f) * aspect);
    if (Cfg().vrFovDeg > 1.f) fovWrite = Deg2Rad(Cfg().vrFovDeg);   // explicit override
    fovWrite = Clamp(fovWrite, 0.1f, 3.1f);                         // the game's own sanity range

    // Split the eyes symmetrically about the game's camera, using the pair's OWN midpoint
    // rather than trusting the runtime's VIEW space to sit exactly between the eyes.
    const Vec3 mid = (rel[0].pose.pos + rel[1].pose.pos) * 0.5f;
    const float measuredIpd = (rel[1].pose.pos - rel[0].pose.pos).Length();
    float ws = Clamp(Cfg().vrWorldScale, 0.25f, 4.f);
    if (Cfg().vrIpdMm > 40.f && measuredIpd > 1e-4f)
        ws *= (Cfg().vrIpdMm * 0.001f) / measuredIpd;   // override what the runtime reports

    std::lock_guard<std::mutex> b(g_batonMtx);
    for (int i = 0; i < 2; ++i) {
        g_pairViews[fi.pairIndex % kPairRing][i] = rel[i];
        g_reqOffset[i] = ToGame(rel[i].pose.pos - mid) * ws;
        g_reqRot[i] = ToGame(rel[i].pose.rot);
    }
    static bool s_ipdLogged = false;
    if (!s_ipdLogged) {
        s_ipdLogged = true;
        LOGI("[stereo] runtime ipd %.1f mm (eye offsets L%.1f R%.1f mm), VIEW-space centre off by "
             "(%.1f, %.1f, %.1f) mm%s", measuredIpd * 1000.f,
             rel[0].pose.pos.x * 1000.f, rel[1].pose.pos.x * 1000.f,
             mid.x * 1000.f, mid.y * 1000.f, mid.z * 1000.f,
             Cfg().vrIpdMm > 40.f ? " [overridden by [VR] IpdMm]" : "");
    }
    g_reqFovWrite = fovWrite;
    g_reqPair = fi.pairIndex;
    g_reqActive = true;
}

// Blits the whole back buffer onto the head-locked quad (cinema and mono fallback).
bool BlitQuad(IVRBackend* vr, const Dx12Frame& f, BlitParams bp) {
    if (ID3D12Resource* dst = vr->AcquireQuadImage()) {
        bp.dstFormat = vr->QuadFormat();
        if (!g_blit.Copy(f.queue, f.backBuffer, D3D12_RESOURCE_STATE_PRESENT,
                         dst, D3D12_RESOURCE_STATE_RENDER_TARGET, bp))
            g_blitFails.fetch_add(1, std::memory_order_relaxed);
        vr->ReleaseQuadImage();
        return true;
    }
    g_blitFails.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// ---- the HUD layer ---------------------------------------------------------------------
// hud.cpp has already taken the UI out of the frame the eyes are cropped from and left it,
// alone and over transparency, in a texture of its own. All that is left here is to move it
// into the runtime's swapchain and say where in the world it hangs.
//
// Note the ORDER this runs in: the placement fields are filled into the same VRSubmitLayer
// the eyes (or the cinema quad) already own, so one xrEndFrame carries the world and the UI
// together and the compositor blends them at headset resolution rather than at the game's.
BlitParams::Alpha HudAlphaMode(const HudFrame& hf) {
    const std::string& k = Cfg().hudKey;
    if (k == "alpha") return BlitParams::Alpha::Src;
    if (k == "luma") return BlitParams::Alpha::Luma;
    if (k == "max") return BlitParams::Alpha::Max;
    // "dual" - but only when the pair was actually captured. hud.cpp declines to replay the
    // UI draws if any of them depth-tests, and then there is only the one image to key on.
    return hf.texOverWhite ? BlitParams::Alpha::Dual : BlitParams::Alpha::Max;
}

int HudLock() {
    const std::string& l = Cfg().hudLock;
    if (l == "head") return QuadLockHead;
    if (l == "world") return QuadLockWorld;
    return QuadLockBody;
}

void ComposeHud(IVRBackend* vr, const Dx12Frame& f, VRSubmitLayer& layer) {
    HudFrame hf;
    if (!HudTakeFrame(hf)) return;                     // HUD off, or this pass drew no UI
    if (!vr->EnsureHudSwapchain(hf.width, hf.height)) return;
    ID3D12Resource* dst = vr->AcquireHudImage();
    if (dst) {
        BlitParams bp;
        bp.dstFormat = vr->HudFormat();
        bp.srcIsShaderResource = true;
        bp.linearizeSrc = Cfg().vrColorFix != "none" &&
                          (Cfg().vrColorFix == "srgb" || Dx12Blitter::StorageIsGammaEncoded(hf.format));
        bp.alphaMode = HudAlphaMode(hf);
        bp.src2 = hf.texOverWhite;
        bp.alphaScale = Clamp(Cfg().hudOpacity, 0.f, 1.f);
        const bool ok = g_blit.Copy(f.queue, hf.tex, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                    dst, D3D12_RESOURCE_STATE_RENDER_TARGET, bp);
        vr->ReleaseHudImage(ok);
        if (!ok) { g_blitFails.fetch_add(1, std::memory_order_relaxed); return; }
    }

    layer.hudValid = true;
    layer.hudDistanceM = Clamp(Cfg().hudDistance, 0.3f, 20.f);
    layer.hudWidthM = Clamp(Cfg().hudWidth, 0.2f, 40.f);
    layer.hudHeightOffsetM = Cfg().hudHeightOffset;
    layer.hudYawDeg = Cfg().hudYawDeg;
    layer.hudPitchDeg = Cfg().hudPitchDeg;
    layer.hudLock = HudLock();
    layer.hudFollowDeg = Clamp(Cfg().hudFollowDeg, 1.f, 180.f);
    layer.hudFollowRadiusM = Clamp(Cfg().hudFollowRadius, 0.05f, 5.f);
    layer.hudRecenter = HudTakeRecenter();
    if (dst) g_hudFrames.fetch_add(1, std::memory_order_relaxed);
}

// Everything that rides on top of the world: the HUD, then the belt's items and the weapon wheel (overlay_layers.h).
void ComposeLayers(IVRBackend* vr, const Dx12Frame& f, VRSubmitLayer& layer) {
    ComposeHud(vr, f, layer);
    OverlayLayersCompose(vr, f, layer);
}

// ---- full stereo: two engine passes, two presents, one XR frame ------------------------
// The frame pump runs a draw-only second engine pass after each real frame; Present is
// synchronous with each pass (measured), so pass 1's present carries the LEFT eye and
// pass 2's the RIGHT. The XR frame opens at pass 1 and closes (submits) at pass 2. Frames
// with no second pass (menus, loading, stereo not requested) close as a cinema quad on the
// next pass-1 present.
// Fade guard: every dangerous world transition (fast travel, death warp, cutscene load)
// fades the screen to black BEFORE tearing the world down - and both fast-travel crashes
// (2026-08-21: a pass-2 DL_PANIC, then a raw INT_OVERFLOW no assert-eater can catch) hit in
// exactly that window, before any other observable signal. So the guard watches the image
// itself: a sharp drop from normal brightness to near-black = fade-out -> suspend pass 2
// until brightness returns (mono while the screen is black is invisible; the player-
// inactive grace takes over during the load screen). A statically dark scene cannot
// trigger it: the HUD alone keeps luma above the threshold, and arming requires the screen
// to have been NORMAL within the last 3 s.
std::atomic<bool> g_fadeGuard{false};

void FadeGuardSample(const Dx12Frame& f) {
    static int s_n = 0;
    if (++s_n % 32) return;   // ~4 samples/s at 144 presents - catches a ~1 s fade early
    uint32_t tagOut = 0; float luma = 0.f;
    if (!Dx12SampleBackbuffer(f.queue, f.backBuffer, 0, &tagOut, &luma)) return;
    static ULONGLONG s_lastNormal = 0;
    const ULONGLONG now = GetTickCount64();
    if (luma > 0.03f) {
        s_lastNormal = now;
        if (g_fadeGuard.exchange(false))
            LOGI("[stereo] fade guard released (luma %.3f) - pass 2 resumes", luma);
        return;
    }
    if (luma < 0.004f && s_lastNormal && now - s_lastNormal < 3000 &&
        !g_fadeGuard.exchange(true))
        LOGI("[stereo] fade-out detected (luma %.4f) - pass 2 suspended until the screen returns",
             luma);
}

bool StereoFadeGuardActive() { return g_fadeGuard.load(std::memory_order_relaxed); }

float StereoHmdFrameAspect() { return g_hmdFrameAspect.load(std::memory_order_relaxed); }

void SaveDesktopEye(const Dx12Frame& f) {
    if (!Cfg().vrMirrorWindow || !g_desktopBlit.Ensure(f.device)) return;
    D3D12_RESOURCE_DESC desc = f.backBuffer->GetDesc();
    if (g_desktopEye) {
        const D3D12_RESOURCE_DESC cached = g_desktopEye->GetDesc();
        if (cached.Width != desc.Width || cached.Height != desc.Height || cached.Format != desc.Format) {
            g_desktopBlit.WaitIdle();
            g_desktopEye->Release();
            g_desktopEye = nullptr;
        }
    }
    if (!g_desktopEye) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(f.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_desktopEye)))) return;
    }
    g_desktopEyeReady = g_desktopBlit.Copy(f.queue, f.backBuffer, D3D12_RESOURCE_STATE_PRESENT,
                                           g_desktopEye, D3D12_RESOURCE_STATE_COMMON);
}

void PresentDesktopEye(const Dx12Frame& f, bool didStereo) {
    if (g_desktopEyeReady && didStereo && Cfg().vrMirrorWindow) {
        const D3D12_RESOURCE_DESC saved = g_desktopEye->GetDesc();
        const D3D12_RESOURCE_DESC current = f.backBuffer->GetDesc();
        // The headset has already copied both eyes. Present the first eye twice to the desktop.
        if (saved.Width == current.Width && saved.Height == current.Height && saved.Format == current.Format &&
            g_desktopBlit.Copy(f.queue, g_desktopEye, D3D12_RESOURCE_STATE_COMMON,
                              f.backBuffer, D3D12_RESOURCE_STATE_PRESENT)) {
            static bool logged = false;
            if (!logged) LOGI("[stereo] desktop mirror uses the first eye of each completed stereo pair");
            logged = true;
        }
    }
    g_desktopEyeReady = false;
}

void FullPresent(IVRBackend* vr, const Dx12Frame& f, const BlitParams& bp) {
    // [VR] FadeGuard, DEFAULT OFF: the luma readback inside the present event is the
    // D3D12Core+0x11f85 crash (2026-08-21: 100% VR startup crash ~3 s in). See config.h.
    if (Cfg().vrFadeGuard) FadeGuardSample(f);
    // A present with the pass tag at 2 is the proof the engine ran the second pass all the
    // way to Flip; the pump's wedged-runner watchdog warns when this stops arriving.
    if (FramePumpCurrentPass() == 2) FramePumpNotePass2Present();
    // ER's renderer may be pipelined one present deep - the image a Present carries can be
    // the PREVIOUS pass's render, in which case eye content is cross-routed and both eyes
    // shimmer (each image is submitted with the other camera's pose). PresentLag selects
    // which pass's present opens the XR frame with the left eye and which closes it with
    // the right:
    //   0: pass 1 opens (its present carries its own render)
    //   1: pass 2 opens (presents lag one pass; verify with [VR] DebugPass2Pitch)
    // Hot-reloads, so the right value can be found live in the headset.
    const int keyLag = DebugKeysPresentLag();
    const int lag = keyLag >= 0 ? keyLag : (Cfg().vrPresentLag != 0 ? 1 : 0);
    const int pass = FramePumpCurrentPass();
    const bool opens = (lag == 0) ? (pass == 1) : (pass == 2);
    const double t0 = NowMs();

    if (opens) {
        if (g_frameOpen) {
            // A stereo pair started (left eye blitted) but its pass 2 never presented -
            // rare stall. Close the dangling XR frame with whatever we have.
            VRSubmitLayer layer;
            // The pair never completed, so there is no stereo to submit - fall back to the
            // flat screen rather than an empty frame. (This used to read a g_quadPending
            // flag that nothing ever set, i.e. it always submitted nothing.)
            if (BlitQuad(vr, f, bp)) layer.quadValid = true;
            layer.quadDistanceM = Cfg().vrCinemaDistance;
            layer.quadWidthM = Cfg().vrCinemaWidth;
            ComposeLayers(vr, f, layer);
            if (!vr->EndFrame(layer)) g_submitFails.fetch_add(1, std::memory_order_relaxed);
            else g_frames.fetch_add(1, std::memory_order_relaxed);
            g_frameOpen = false;
        }
        if (g_pumpStalled) {
            g_pumpStalled = false;
            // Trace the first 48 queue events of the window that matters: live stereo pops.
            g_repTraceLeft.store(48, std::memory_order_relaxed);
            LOGI("[stereo] second pass is back; stereo pairs resume");
        }
        g_lastOpenTick = GetTickCount64();
        VRFrameInfo fi;
        if (!WaitBegin(vr, fi)) return;
        g_openFi = fi;
        PublishEyeRequest(vr, f, fi);

        StereoEyeReport rep;
        bool leftBlitted = false;
        if (fi.shouldRender && PopReportForEye(0, rep))
            leftBlitted = BlitEyeFromReport(vr, f, bp, rep);
        if (leftBlitted) {
            // The pair completes at pass 2's present; hold the XR frame open until then.
            SaveDesktopEye(f);
            g_frameOpen = true;
        } else {
            // Mono frame (menu, loading, warm-up): begin-blit-end within THIS present,
            // exactly like cinema mode. Holding the frame open until the next present made
            // every quad submission one present late - a ~16 ms head-locked lag that read
            // as jitter the moment the head moved, even in the main menu.
            VRSubmitLayer layer;
            if (fi.shouldRender && BlitQuad(vr, f, bp)) layer.quadValid = true;
            layer.quadDistanceM = Cfg().vrCinemaDistance;
            layer.quadWidthM = Cfg().vrCinemaWidth;
            ComposeLayers(vr, f, layer);
            if (!vr->EndFrame(layer)) g_submitFails.fetch_add(1, std::memory_order_relaxed);
            else g_frames.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        if (!g_frameOpen) {
            // With PresentLag=1 the closing pass is pass 1 - the ONLY pass menus and mono
            // frames ever present from - so the immediate cinema treatment lives here.
            if (lag == 1) {
                // Normally a live report queue means "a pair is in flight, pass 2 will open
                // it" and this present has nothing to do. But if pass 2 has not arrived for
                // kPumpStallMs there is no pair coming - the game has stopped stashing a
                // second-eye camera (a full-screen menu does exactly this) - and continuing
                // to wait submits nothing at all. Fall through to the flat path instead.
                const ULONGLONG now = GetTickCount64();
                const bool pumpStalled = !g_lastOpenTick || now - g_lastOpenTick > kPumpStallMs;
                if (ReportsLive() && !pumpStalled) return;
                if (pumpStalled) {
                    // Stale reports would otherwise keep the queue permanently "live" and
                    // mis-phase the first pair when the pump comes back.
                    ResetReports();
                    if (!g_pumpStalled) {
                        g_pumpStalled = true;
                        LOGI("[stereo] no second pass for %llu ms - the game is not producing "
                             "stereo pairs (menu, cutscene); submitting flat frames until it "
                             "does. The HUD layer keeps going.", now - g_lastOpenTick);
                    }
                    g_monoStalls.fetch_add(1, std::memory_order_relaxed);
                }
                VRFrameInfo fi;
                if (!WaitBegin(vr, fi)) return;
                PublishEyeRequest(vr, f, fi);
                VRSubmitLayer layer;
                if (fi.shouldRender && BlitQuad(vr, f, bp)) layer.quadValid = true;
                layer.quadDistanceM = Cfg().vrCinemaDistance;
                layer.quadWidthM = Cfg().vrCinemaWidth;
                ComposeLayers(vr, f, layer);
                if (!vr->EndFrame(layer)) g_submitFails.fetch_add(1, std::memory_order_relaxed);
                else g_frames.fetch_add(1, std::memory_order_relaxed);
                g_lastSubmitMs.store((float)(NowMs() - t0), std::memory_order_relaxed);
            }
            return;
        }
        StereoEyeReport rep;
        if (g_openFi.shouldRender && PopReportForEye(1, rep))
            BlitEyeFromReport(vr, f, bp, rep);
        VRSubmitLayer layer;
        const bool didStereo = g_submitValid[0] && g_submitValid[1];
        if (didStereo) {
            layer.projectionValid = true;
            layer.views[0] = g_submit[0];
            layer.views[1] = g_submit[1];
        } else {
            // Half a pair is not a stereo frame; show the flat screen rather than nothing.
            if (BlitQuad(vr, f, bp)) layer.quadValid = true;
            layer.quadDistanceM = Cfg().vrCinemaDistance;
            layer.quadWidthM = Cfg().vrCinemaWidth;
        }
        ComposeLayers(vr, f, layer);
        if (!vr->EndFrame(layer)) g_submitFails.fetch_add(1, std::memory_order_relaxed);
        else {
            g_frames.fetch_add(1, std::memory_order_relaxed);
            if (didStereo) {
                g_stereoFrames.fetch_add(1, std::memory_order_relaxed);
                g_freshStereoSubmits.fetch_add(1, std::memory_order_relaxed);
                HudNoteStereoFrame();
            }
        }
        PresentDesktopEye(f, didStereo);
        g_frameOpen = false;
    }
    g_lastSubmitMs.store((float)(NowMs() - t0), std::memory_order_relaxed);
}

// ---- [VR] AsyncSubmit: the XR frame loop on its own thread ------------------------------
// The thread runs xrWaitFrame -> xrBeginFrame -> xrEndFrame at the headset's own pace and
// submits whatever the game finished last; the game's presents never block in the runtime.
// A pair that misses a headset frame shows one frame later instead of costing the game a
// whole extra frame of waiting (the synchronous loop parks the game thread to the NEXT slot,
// and VDXR then halves the app's rate - the 45/90 Hz "rubberband in waves").
// Leave a visible stereo pair available to the compositor while the next pair finishes.
// Wait before opening the next OpenXR frame, without holding the publish lock or
// forcing a target rate. Menus and stalled gameplay still have a bounded fallback.
int64_t PanelPeriodNs(IVRBackend* vr, const VRFrameInfo& fi, int64_t previous) {
    const float panel = vr->DisplayRefreshHz();
    if (panel >= 50.f && panel <= 240.f) return static_cast<int64_t>(std::llround(1.0e9 / panel));
    const int64_t sample = fi.displayPeriodNs;
    // Some runtimes lengthen the predicted period on downshift. Keep the
    // physical-rate estimate instead of dividing the new half-rate again.
    if (sample >= 4000000 && sample <= 20000000 &&
        (!previous || sample < previous * 3 / 2)) {
        if (previous && std::abs(sample - previous) <= previous / 100) return previous;
        const auto hz = std::llround(1.0e9 / sample);
        return static_cast<int64_t>(std::llround(1.0e9 / hz));
    }
    return previous;
}

struct ReplayCadenceStats {
    uint64_t last = 0;
    unsigned samples = 0, early = 0, onHalf = 0, late = 0;
    int64_t sumNs = 0, maxNs = 0, refreshNs = 0;

    void Observe(const VRFrameInfo& fi, IVRBackend* vr) {
        refreshNs = PanelPeriodNs(vr, fi, refreshNs);
        if (!refreshNs || fi.displayTimeNs <= 0) return;
        const auto display = static_cast<uint64_t>(fi.displayTimeNs);
        if (last && display > last) {
            const auto gap = static_cast<int64_t>(display - last);
            if (gap < 1000000000) {
                ++samples;
                sumNs += gap;
                maxNs = std::max(maxNs, gap);
                if (gap < 3 * refreshNs / 2) ++early;
                else if (gap <= 5 * refreshNs / 2) ++onHalf;
                else ++late;
            }
        }
        last = display;
    }

    void Print() {
        if (!samples) return;
        LOGI("[replay cadence] panel %.1f Hz, %u fresh-pair intervals: %.2f ms avg / %.2f ms max; "
             "one refresh %u, two refreshes %u, three or more %u",
             1e9 / refreshNs, samples,
             sumNs / (1e6 * samples), maxNs / 1e6, early, onHalf, late);
        samples = early = onHalf = late = 0;
        sumNs = maxNs = 0;
    }

    void Clear() {
        last = 0;
        samples = early = onHalf = late = 0;
        sumNs = maxNs = 0;
    }
};

void AsyncXrLoop(IVRBackend* vr) {
    // Named, so profilers and the submission census can tell its runtime calls from the game's.
    using SetDesc = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    if (auto fn = (SetDesc)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))
        fn(GetCurrentThread(), L"ERVR XR");
    LOGI("[stereo] AsyncSubmit: the XR frame loop runs on its own thread - the headset gets a frame every "
         "refresh with the newest finished stereo pair, the game is never held by the runtime");
    uint64_t lastSeq = 0, lastStereoSeq = 0, minimumWakeSeq = 0;
    ReplayCadenceStats cadence;
    struct PoseTiming {
        unsigned count = 0;
        double sumMs = 0.0, minMs = 0.0, maxMs = 0.0;
        void Observe(double ms) {
            if (!count) minMs = maxMs = ms;
            minMs = std::min(minMs, ms);
            maxMs = std::max(maxMs, ms);
            sumMs += ms;
            ++count;
        }
    };
    PoseTiming freshPose, repeatedPose;
    int64_t lastVisibleTime = 0;
    bool wasHidden = false;
    double lastLog = NowMs(), lastRateWarn = 0.0;
    long stereoShown = 0;   // headset frames this window that showed a stereo pair (the world, not the big screen)
    while (g_async.running.load(std::memory_order_acquire)) {
        VRFrameInfo fi;
        if (!WaitBegin(vr, fi)) {
            wasHidden = true;
            g_async.shouldRender.store(false, std::memory_order_relaxed);
            Sleep(2);
            continue;
        }
        const bool resumed = fi.shouldRender && lastVisibleTime > 0 &&
            (wasHidden || fi.displayTimeNs < lastVisibleTime || fi.displayTimeNs - lastVisibleTime > 250000000);
        if (resumed) {
            cadence.Clear();
            g_replayWakeSerial.fetch_add(1, std::memory_order_release);
        }
        g_async.period.store(fi.displayPeriodNs, std::memory_order_relaxed);
        g_async.shouldRender.store(fi.shouldRender, std::memory_order_relaxed);
        g_async.displayTime.store(fi.displayTimeNs, std::memory_order_release);
        bool ok = false, stereo = false;
        if (!fi.shouldRender) {
            wasHidden = true;
            // Not visible (headset off the face, tracking lost): the runtime throttles xrEndFrame (VDXR ~100 ms a
            // call, 2026-11-12) - an empty frame, and never under the submit lock the game's presents need.
            VRSubmitLayer none;
            none.gpuComplete = true;   // no images: nothing to sync
            if (!vr->EndFrame(none)) g_submitFails.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        wasHidden = false;
        lastVisibleTime = fi.displayTimeNs;
        {
            std::unique_lock<std::mutex> g(g_async.mtx);
            if (resumed) {
                // The cached layer and any queued pair may have been rendered before tracking resumed.
                minimumWakeSeq = g_async.seq.load(std::memory_order_relaxed) + (g_async.pendingHave ? 2 : 1);
                LOGI("[stereo] headset resumed: waiting for a new frame before reusing the projection layer");
            }
            if (g_async.deferred && AsyncPromoteLocked(vr)) g_async.promotedByXr.fetch_add(1, std::memory_order_relaxed);
            const uint64_t s = g_async.seq.load(std::memory_order_relaxed);
            const bool waitingForWakeFrame = s < minimumWakeSeq;
            VRSubmitLayer layer;
            if (!waitingForWakeFrame && g_async.have && !g_async.promotionBlocked) {
                layer = g_async.layer;
                g_async.layer.hudRecenter = false;   // one-shot: the first submit carries it
            }
            if (!waitingForWakeFrame) {
                (s != lastSeq ? g_async.fresh : g_async.repeats).fetch_add(1, std::memory_order_relaxed);
                lastSeq = s;
            } else {
                layer.gpuComplete = true;
            }
            stereo = layer.projectionValid;
            const bool overlap = g_async.deferred && vr->CanOverlapDeferredSubmit();
            if (overlap) {
                g_async.submitting = true;
                g.unlock();
            }
            ok = vr->EndFrame(layer);
            if (overlap) {
                g.lock();
                g_async.submitting = false;
                g_async.submitDone.notify_one();
            }
            if (ok && stereo && layer.headPoseTimeSec > 0.0) {
                const double deltaMs = (fi.displayTimeSec - layer.headPoseTimeSec) * 1000.0;
                (s == lastStereoSeq ? repeatedPose : freshPose).Observe(deltaMs);
            }
            if (ok && stereo && s != lastStereoSeq) {
                if (g_mode.load(std::memory_order_relaxed) == static_cast<int>(StereoMode::Replay)) cadence.Observe(fi, vr);
                g_freshStereoSubmits.fetch_add(1, std::memory_order_relaxed);
                lastStereoSeq = s;
            }
            if (ok && !waitingForWakeFrame && !g_async.promotionBlocked) g_async.shownSeq.store(s, std::memory_order_release);
        }
        if (!ok) g_submitFails.fetch_add(1, std::memory_order_relaxed);
        else {
            g_frames.fetch_add(1, std::memory_order_relaxed);
            if (stereo) { g_stereoFrames.fetch_add(1, std::memory_order_relaxed); ++stereoShown; }
        }
        SetEvent(g_async.shownEvent);   // replay mode paces the game to these
        const double now = NowMs();
        if (now - lastLog > 5000.0) {
            const long fr = g_async.fresh.exchange(0), rp = g_async.repeats.exchange(0);
            LOGD("[stereo] AsyncSubmit 5 s: %ld headset frames showed a new stereo pair, %ld the previous one again%s",
                 fr, rp, "");
            if (g_mode.load() == (int)StereoMode::Replay) {
                const long rw = g_async.retireWaits.exchange(0);
                const long long rus = g_async.retireWaitUs.exchange(0);
                char def[224] = "";
                if (g_async.deferred)
                    snprintf(def, sizeof def, " | finished frames promoted by the XR thread %ld, by the next present "
                             "%ld; that present waited on the GPU %ld times, %.2f ms avg, %ld timed out",
                             g_async.promotedByXr.exchange(0), g_async.promotedByPresent.exchange(0), rw,
                             rw ? (double)rus / 1000.0 / rw : 0.0, g_async.retireTimeouts.exchange(0));
                LOGI("[stereo] replay 5 s: %ld headset frames with a new pair, %ld repeating the last, %ld engine frames "
                     "dropped (no whole replay), %ld switches to the big screen%s", fr, rp, g_replayDropped.exchange(0),
                     g_replayFlatSwitches.exchange(0), def);
                // The pairs/s warning in the heartbeat follows the full-stereo frame pump, which single-frame stereo
                // does not run: a 2026-11-15 log (Quest 3 on Link, 72 Hz) showed 12-15 new pairs a second for twenty
                // minutes and never said so. Only while the world shows (stereo), not menus or loading.
                const double secs = (now - lastLog) / 1000.0;
                const double hz = secs > 0.0 ? (fr + rp) / secs : 0.0, pairs = secs > 0.0 ? fr / secs : 0.0;
                if (hz > 30.0 && pairs < hz * 0.92 && stereoShown * 10 >= (fr + rp) * 9 && now - lastRateWarn > 30000.0) {
                    lastRateWarn = now;
                    LOGW("[stereo] %.0f new stereo pairs/s against a %.0f Hz headset: the runtime reprojects the "
                         "missing frames (judder, added latency). Lower Resolution in the launcher or the game's "
                         "graphics settings; the [replay] GPU ms lines say which eye's work is the bulk.", pairs, hz);
                }
            }
            cadence.Print();
            if (freshPose.count || repeatedPose.count) {
                LOGI("[wake pose] display minus tracking target ms, min/avg/max: fresh %u (%.1f/%.1f/%.1f), "
                     "repeated %u (%.1f/%.1f/%.1f), runtime period %.2f ms",
                     freshPose.count, freshPose.minMs, freshPose.count ? freshPose.sumMs / freshPose.count : 0.0,
                     freshPose.maxMs, repeatedPose.count, repeatedPose.minMs,
                     repeatedPose.count ? repeatedPose.sumMs / repeatedPose.count : 0.0, repeatedPose.maxMs,
                     fi.displayPeriodNs * 1e-6);
                freshPose = {};
                repeatedPose = {};
            }
            stereoShown = 0;
            lastLog = now;
        }
    }
}

// The frame a pair begun now will be shown in: one refresh after the XR thread's newest.
bool AsyncFrameInfo(VRFrameInfo& fi) {
    const int64_t t = g_async.displayTime.load(std::memory_order_acquire);
    if (!t) return false;
    fi.displayPeriodNs = g_async.period.load(std::memory_order_relaxed);
    fi.displayTimeNs = t + fi.displayPeriodNs;
    fi.displayTimeSec = (double)fi.displayTimeNs * 1e-9;
    fi.shouldRender = g_async.shouldRender.load(std::memory_order_relaxed);
    fi.pairIndex = ++g_async.pairIndex;
    fi.waitMs = 0.f;
    return true;
}

// Caller holds g_async.mtx.
void AsyncReleaseHeldLocked(IVRBackend* vr) {
    for (int e = 0; e < 2; ++e)
        if (g_async.held[e]) { vr->ReleaseEyeImage((VREye)e); g_async.held[e] = false; }
}

// ---- deferred publishing (see AsyncSubmitState::deferred) ----
// Caller holds g_async.mtx. The pending frame becomes the published one once the GPU has finished it.
bool AsyncPromoteLocked(IVRBackend* vr) {
    if (g_async.submitting || !g_async.pendingHave || !g_async.fence ||
        g_async.fence->GetCompletedValue() < g_async.pendingFence) return false;
    if (!vr->FlushDeferredReleases()) {
        g_async.promotionBlocked = true;
        return false;
    }
    g_async.layer = g_async.pending;
    g_async.layer.gpuComplete = true;
    g_async.have = true;
    g_async.pendingHave = false;
    g_async.promotionBlocked = false;
    g_async.seq.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Render thread, before a present's first acquire: the frame still pending must be released first - the runtime
// lends one image per swapchain at a time. Waits up to maxMs for its GPU work; false = still not finished.
bool AsyncRetirePending(IVRBackend* vr, double maxMs) {
    uint64_t want = 0;
    {
        std::lock_guard<std::mutex> g(g_async.mtx);
        if (!g_async.pendingHave) return true;
        if (AsyncPromoteLocked(vr)) { g_async.promotedByPresent.fetch_add(1, std::memory_order_relaxed); return true; }
        want = g_async.pendingFence;
    }
    const double t0 = NowMs();
    while (g_async.fence->GetCompletedValue() < want) {
        const double left = maxMs - (NowMs() - t0);
        if (left <= 0.0) break;
        if (FAILED(g_async.fence->SetEventOnCompletion(want, g_async.fenceEvent))) break;
        WaitForSingleObject(g_async.fenceEvent, (DWORD)left + 1);
    }
    std::unique_lock<std::mutex> g(g_async.mtx);
    const double left = maxMs - (NowMs() - t0);
    if (g_async.submitting && left > 0.0) {
        g_async.submitDone.wait_for(g, std::chrono::duration<double, std::milli>(left),
                                    [] { return !g_async.submitting; });
    }
    g_async.retireWaits.fetch_add(1, std::memory_order_relaxed);
    g_async.retireWaitUs.fetch_add((long long)((NowMs() - t0) * 1000.0), std::memory_order_relaxed);
    if (!g_async.pendingHave) return true;   // the XR thread promoted it meanwhile
    if (AsyncPromoteLocked(vr)) { g_async.promotedByPresent.fetch_add(1, std::memory_order_relaxed); return true; }
    g_async.retireTimeouts.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// Render thread, after a present's last blit: its layer is published pending behind a fence on the game's queue.
void AsyncSetPending(const Dx12Frame& f, const VRSubmitLayer& layer) {
    if (FAILED(f.queue->Signal(g_async.fence, ++g_async.fenceVal))) return;
    std::lock_guard<std::mutex> g(g_async.mtx);
    g_async.pending = layer;
    g_async.pendingFence = g_async.fenceVal;
    g_async.pendingHave = true;
}

// The flat screen (menus, loading, warm-up), published for the XR thread.
void AsyncPublishFlat(IVRBackend* vr, const Dx12Frame& f, const BlitParams& bp, bool shouldRender) {
    if (g_async.deferred) {
        {
            std::lock_guard<std::mutex> g(g_async.mtx);
            AsyncReleaseHeldLocked(vr);   // queued: performed when this frame is promoted
        }
        VRSubmitLayer layer;
        if (shouldRender && BlitQuad(vr, f, bp)) layer.quadValid = true;
        layer.quadDistanceM = Cfg().vrCinemaDistance;
        layer.quadWidthM = Cfg().vrCinemaWidth;
        ComposeLayers(vr, f, layer);
        AsyncSetPending(f, layer);
        return;
    }
    std::lock_guard<std::mutex> g(g_async.mtx);
    AsyncReleaseHeldLocked(vr);
    VRSubmitLayer layer;
    if (shouldRender && BlitQuad(vr, f, bp)) layer.quadValid = true;
    layer.quadDistanceM = Cfg().vrCinemaDistance;
    layer.quadWidthM = Cfg().vrCinemaWidth;
    ComposeLayers(vr, f, layer);
    g_async.layer = layer;
    g_async.have = true;
    g_async.seq.fetch_add(1, std::memory_order_relaxed);
}

// FullPresent's twin for AsyncSubmit: the same pairing of presents to eyes (PresentLag and
// all), but the opening present blits and HOLDS the first eye, and the closing one blits the
// second and publishes the pair - no xrWaitFrame, xrBeginFrame or xrEndFrame on this thread.
void FullPresentAsync(IVRBackend* vr, const Dx12Frame& f, const BlitParams& bp) {
    if (Cfg().vrFadeGuard) FadeGuardSample(f);
    if (FramePumpCurrentPass() == 2) FramePumpNotePass2Present();
    const int keyLag = DebugKeysPresentLag();
    const int lag = keyLag >= 0 ? keyLag : (Cfg().vrPresentLag != 0 ? 1 : 0);
    const int pass = FramePumpCurrentPass();
    const bool opens = (lag == 0) ? (pass == 1) : (pass == 2);
    const double t0 = NowMs();

    if (opens) {
        if (g_frameOpen) {
            // A pair started but its closing present never came: drop the half pair, show the flat screen.
            AsyncPublishFlat(vr, f, bp, g_openFi.shouldRender);
            g_frameOpen = false;
        }
        if (g_pumpStalled) {
            g_pumpStalled = false;
            g_repTraceLeft.store(48, std::memory_order_relaxed);
            LOGI("[stereo] second pass is back; stereo pairs resume");
        }
        g_lastOpenTick = GetTickCount64();
        VRFrameInfo fi;
        if (!AsyncFrameInfo(fi)) return;   // the XR thread has not had its first frame yet
        g_openFi = fi;
        PublishEyeRequest(vr, f, fi);
        StereoEyeReport rep;
        bool leftBlitted = false;
        if (fi.shouldRender && PopReportForEye(0, rep)) leftBlitted = BlitEyeFromReport(vr, f, bp, rep, true);
        if (leftBlitted) {
            SaveDesktopEye(f);
            g_frameOpen = true;
        } else AsyncPublishFlat(vr, f, bp, fi.shouldRender);
    } else {
        if (!g_frameOpen) {
            if (lag == 1) {
                const ULONGLONG now = GetTickCount64();
                const bool pumpStalled = !g_lastOpenTick || now - g_lastOpenTick > kPumpStallMs;
                if (ReportsLive() && !pumpStalled) return;
                if (pumpStalled) {
                    ResetReports();
                    if (!g_pumpStalled) {
                        g_pumpStalled = true;
                        LOGI("[stereo] no second pass for %llu ms - the game is not producing "
                             "stereo pairs (menu, cutscene); submitting flat frames until it "
                             "does. The HUD layer keeps going.", now - g_lastOpenTick);
                    }
                    g_monoStalls.fetch_add(1, std::memory_order_relaxed);
                }
                VRFrameInfo fi;
                if (!AsyncFrameInfo(fi)) return;
                PublishEyeRequest(vr, f, fi);
                AsyncPublishFlat(vr, f, bp, fi.shouldRender);
                g_lastSubmitMs.store((float)(NowMs() - t0), std::memory_order_relaxed);
            }
            return;
        }
        StereoEyeReport rep;
        if (g_openFi.shouldRender && PopReportForEye(1, rep)) BlitEyeFromReport(vr, f, bp, rep, true);
        g_frameOpen = false;
        const bool didStereo = g_async.held[0] && g_async.held[1];
        {
            std::lock_guard<std::mutex> g(g_async.mtx);
            AsyncReleaseHeldLocked(vr);
            VRSubmitLayer layer;
            if (didStereo) {
                layer.projectionValid = true;
                layer.views[0] = g_submit[0];
                layer.views[1] = g_submit[1];
            } else {
                if (BlitQuad(vr, f, bp)) layer.quadValid = true;
                layer.quadDistanceM = Cfg().vrCinemaDistance;
                layer.quadWidthM = Cfg().vrCinemaWidth;
            }
            ComposeLayers(vr, f, layer);
            g_async.layer = layer;
            g_async.have = true;
            g_async.seq.fetch_add(1, std::memory_order_relaxed);
        }
        if (didStereo) HudNoteStereoFrame();
        PresentDesktopEye(f, didStereo);
    }
    g_lastSubmitMs.store((float)(NowMs() - t0), std::memory_order_relaxed);
}

// ---- [VR] StereoMode=replay: single-frame stereo -----------------------------------------------------
// One engine pass per headset frame, drawn for the left eye. In the present that shows it: the left eye is
// blitted, the frame's replay (GPU camera patch + the shadow lists) goes on the queue behind that blit, and
// the right eye is blitted from the back buffer the replay drew. The XR thread (AsyncSubmit) submits pairs.
ULONGLONG g_lastReplayPair = 0;
std::atomic<long> g_replayDropped{0};
std::atomic<long> g_replayFlatSwitches{0};

// The big screen only when stereo has really stopped. A menu, a loading screen or a cutscene stops the game's eye
// reports: the big screen after kPumpStallMs, as in full stereo. Frames that are reported but cannot be replayed are
// a hiccup: the last pair stays up (the compositor still turns it with the head) for kReplayStallMs before the big
// screen. One threshold for both flipped the headset to the big screen and straight back in play (2026-11-12, the
// first test with a player: bursts of frames with a list the replay held no shadow of).
constexpr ULONGLONG kReplayStallMs = 500;
bool g_replayFlatShown = false;
ULONGLONG g_replayFlatSince = 0;

void ReplayShowFlat(IVRBackend* vr, const Dx12Frame& f, const BlitParams& bp, bool shouldRender, const char* why) {
    if (!g_replayFlatShown) {
        g_replayFlatShown = true;
        g_replayFlatSince = GetTickCount64();
        g_replayFlatSwitches.fetch_add(1, std::memory_order_relaxed);
        if (g_lastReplayPair)
            LOGI("[stereo] replay: no stereo pair for %llu ms (%s) - the big screen until pairs resume",
                 g_replayFlatSince - g_lastReplayPair, why);
    }
    AsyncPublishFlat(vr, f, bp, shouldRender);
}

void WaitForPreviousReplayPair(uint64_t sequence) {
    const ULONGLONG start = GetTickCount64();
    while (sequence > 0 && g_async.shownSeq.load(std::memory_order_acquire) < sequence &&
           GetTickCount64() - start < 14)
        WaitForSingleObject(g_async.shownEvent, 2);
}

void ReplayPresentAsync(IVRBackend* vr, const Dx12Frame& f, const BlitParams& bp) {
    const double t0 = NowMs();
    static double previousPairEnd = 0;
    const double priorEnd = previousPairEnd;
    previousPairEnd = 0;
    VRFrameInfo fi;
    if (!AsyncFrameInfo(fi)) return;   // the XR thread has not had its first frame yet
    static uint64_t wakeSeen = 0; // only the present thread updates the reports it consumes
    const uint64_t wake = g_replayWakeSerial.load(std::memory_order_acquire);
    if (wake != wakeSeen) {
        std::lock_guard<std::mutex> lock(g_batonMtx);
        const int discarded = g_repCount;
        g_firstReplayReport = g_reqPair + 1;
        g_reqActive = false;
        g_repHead = g_repCount = 0;
        g_lastPoppedValid[0] = g_lastPoppedValid[1] = false;
        g_submitValid[0] = g_submitValid[1] = false;
        wakeSeen = wake;
        LOGI("[wake pose] restarted stereo camera reports at pair %llu (discarded %d)",
             (unsigned long long)g_firstReplayReport, discarded);
    }
    if (fi.shouldRender)
        PublishEyeRequest(vr, f, fi);  // the eye geometry the next engine frame latches
    else {
        std::lock_guard<std::mutex> lock(g_batonMtx);
        g_reqActive = false;
    }
    StereoEyeReport rep;
    const bool haveRep = fi.shouldRender && PopReportForEye(0, rep);
    // Deferred publishing: the previous present's frame is released (shown) before this one acquires anything.
    // Its GPU work began a whole engine frame ago, so this rarely waits; when it does, it is the GPU pacing us.
    const double retireStart = NowMs();
    if (g_async.deferred && !AsyncRetirePending(vr, 40.0)) {
        g_replayDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const double retireMs = NowMs() - retireStart;
    if (!haveRep) {
        // No stereo frame (menus, loading, cutscenes): the flat screen once the pairs have stopped.
        if (GetTickCount64() - g_lastReplayPair > kPumpStallMs)
            ReplayShowFlat(vr, f, bp, fi.shouldRender,
                           fi.shouldRender ? "the game drew no stereo frame: menu, loading or cutscene"
                                           : "the headset is not showing the game");
        return;
    }
    if (!ReplayStereoCanSubmit()) {
        // This frame cannot be replayed whole: drop it - the headset shows the previous pair once more, which a
        // missing right eye or a left eye with a stale pose would not be.
        g_replayDropped.fetch_add(1, std::memory_order_relaxed);
        if (GetTickCount64() - g_lastReplayPair > kReplayStallMs) {
            char why[96];
            snprintf(why, sizeof why, "frames could not be replayed: %s", ReplayStereoBlocker());
            ReplayShowFlat(vr, f, bp, true, why);
        }
        return;
    }
    const double leftStart = NowMs();
    EyeBlitTiming leftTiming, rightTiming;
    if (!BlitEyeFromReport(vr, f, bp, rep, true, &leftTiming)) {
        // Deferred, a failed blit's image waits for a release only a published frame performs: show flat once.
        if (g_async.deferred) ReplayShowFlat(vr, f, bp, true, "the left eye's blit failed");
        return;
    }
    const bool amdProbeLeft = AmdFrameGenProbeLeft(f);
    const double replayStart = NowMs();
    StereoEyeReport right = rep;
    right.eye = 1;
    BlitParams warp = bp;
    const bool wantsReconstruction = ReplayStereoPrepareReconstructedEye(f, rep.fovY, warp);
    const bool reconstructed = wantsReconstruction && BlitEyeFromReport(vr, f, warp, right, true, &rightTiming);
    bool realReplay = false;
    if (reconstructed) ReplayStereoPresentEnd(f); // retire the captured lists and release the game's signals
    else {
        realReplay = ReplayStereoSubmitSecondEye(f);
        if (!realReplay) g_replayDropped.fetch_add(1, std::memory_order_relaxed);
    }
    const double rightStart = reconstructed ? replayStart : NowMs();
    if (!reconstructed) BlitEyeFromReport(vr, f, bp, right, true, &rightTiming);
    static unsigned warped = 0, replayed = 0;
    static double lastWarpLog = 0;
    if (reconstructed) ++warped;
    else ++replayed;
    if (NowMs() - lastWarpLog >= 5000) {
        if (Cfg().replayReconstructionLive)
            LOGI("[reconstruction] 5 s: %u warped right eyes, %u real replays", warped, replayed);
        warped = replayed = 0;
        lastWarpLog = NowMs();
    }
    const double publishStart = NowMs();
    const bool didStereo = g_async.held[0] && g_async.held[1];
    double lockMs = 0, releaseMs = 0, hudMs = 0, overlayMs = 0, queueMs = 0;
    const auto composeTimed = [&](VRSubmitLayer& layer) {
        const double start = NowMs();
        ComposeHud(vr, f, layer);
        const double hudEnd = NowMs();
        OverlayLayersCompose(vr, f, layer);
        hudMs = hudEnd - start;
        overlayMs = NowMs() - hudEnd;
    };
    if (g_async.deferred) {
        {
            const double lockStart = NowMs();
            std::lock_guard<std::mutex> g(g_async.mtx);
            const double releaseStart = NowMs();
            lockMs = releaseStart - lockStart;
            AsyncReleaseHeldLocked(vr);
            releaseMs = NowMs() - releaseStart;   // queued: performed when this frame is promoted
        }
        VRSubmitLayer layer;
        if (didStereo) {
            layer.projectionValid = true;
            layer.views[0] = g_submit[0];
            layer.views[1] = g_submit[1];
            layer.headPoseTimeSec = rep.headPoseTimeSec;
        } else {
            if (BlitQuad(vr, f, bp)) layer.quadValid = true;
            layer.quadDistanceM = Cfg().vrCinemaDistance;
            layer.quadWidthM = Cfg().vrCinemaWidth;
        }
        composeTimed(layer);
        const double queueStart = NowMs();
        AsyncSetPending(f, layer);
        queueMs = NowMs() - queueStart;
    } else {
        const double lockStart = NowMs();
        std::lock_guard<std::mutex> g(g_async.mtx);
        const double releaseStart = NowMs();
        lockMs = releaseStart - lockStart;
        AsyncReleaseHeldLocked(vr);
        releaseMs = NowMs() - releaseStart;
        VRSubmitLayer layer;
        if (didStereo) {
            layer.projectionValid = true;
            layer.views[0] = g_submit[0];
            layer.views[1] = g_submit[1];
            layer.headPoseTimeSec = rep.headPoseTimeSec;
        } else {
            if (BlitQuad(vr, f, bp)) layer.quadValid = true;
            layer.quadDistanceM = Cfg().vrCinemaDistance;
            layer.quadWidthM = Cfg().vrCinemaWidth;
        }
        composeTimed(layer);
        g_async.layer = layer;
        g_async.have = true;
        g_async.seq.fetch_add(1, std::memory_order_relaxed);
    }
    if (didStereo) {
        g_lastReplayPair = GetTickCount64();
        HudNoteStereoFrame();
        if (g_replayFlatShown) {
            g_replayFlatShown = false;
            LOGI("[stereo] replay: stereo pairs resume after %llu ms on the big screen", g_lastReplayPair - g_replayFlatSince);
        }
    }
    float amdFovY = rep.fovY;
    if (Cfg().vrFovAxis == "horizontal" && f.width && f.height)
        amdFovY = 2.f * std::atan(std::tan(amdFovY * 0.5f) * float(f.height) / float(f.width));
    AmdFrameGenProbeRight(f, amdProbeLeft, didStereo && realReplay, amdFovY);
    const double paceStart = NowMs();
    g_lastSubmitMs.store((float)(paceStart - t0), std::memory_order_relaxed);
    // Pace the game to the headset: never more than one pair waiting. A game faster than the refresh would
    // otherwise finish two pairs inside one headset frame now and then and the first is never shown (a
    // judder every ~25 frames at 94 vs 90 Hz); a slower one never waits here. The pair to have been shown is
    // the previous one: published last present (or, deferred, promoted at this one's start at the latest -
    // this present's own is still pending on the GPU and not counted in seq yet).
    const uint64_t published = g_async.seq.load(std::memory_order_relaxed);
    const uint64_t mustHaveShown = g_async.deferred ? published : (published ? published - 1 : 0);
    WaitForPreviousReplayPair(mustHaveShown);

    // Render-thread wall time for successful pairs. GPU execution and failed retirement
    // attempts are reported separately by the replay and deferred submission counters.
    if (!didStereo || !replayed) return;
    enum Stage { Retire, LeftBlit, ReplaySubmit, RightBlit, Publish, Pace, StageCount };
    static double sums[StageCount]{}, maxima[StageCount]{};
    static unsigned samples = 0;
    const double end = NowMs();
    previousPairEnd = end;
    static double reportStart = t0;
    // Outside this callback includes engine work, other Present hooks and their waits.
    static double outsideSum = 0, outsideMax = 0;
    static unsigned outsideSamples = 0;
    if (priorEnd > 0) {
        const double outsideMs = t0 - priorEnd;
        outsideSum += outsideMs;
        outsideMax = std::max(outsideMax, outsideMs);
        ++outsideSamples;
    }
    const double details[]{leftTiming.acquireMs, leftTiming.copySubmitMs,
                           rightTiming.acquireMs, rightTiming.copySubmitMs,
                           lockMs, releaseMs, hudMs, overlayMs, queueMs};
    static double detailSums[9]{}, detailMax[9]{};
    for (int i = 0; i < 9; ++i) {
        detailSums[i] += details[i];
        detailMax[i] = std::max(detailMax[i], details[i]);
    }
    const double times[StageCount]{
        retireMs, replayStart - leftStart, rightStart - replayStart,
        publishStart - rightStart, paceStart - publishStart, end - paceStart};
    for (int stage = 0; stage < StageCount; ++stage) {
        sums[stage] += times[stage];
        maxima[stage] = std::max(maxima[stage], times[stage]);
    }
    ++samples;
    if (end - reportStart >= 5000.0) {
        LOGI("[replay timing] %u pairs, render-thread ms avg/max: retire %.2f/%.2f, "
             "left blit %.2f/%.2f, replay submit %.2f/%.2f, right blit %.2f/%.2f, "
             "publish %.2f/%.2f, pace %.2f/%.2f",
             samples, sums[Retire] / samples, maxima[Retire], sums[LeftBlit] / samples, maxima[LeftBlit],
             sums[ReplaySubmit] / samples, maxima[ReplaySubmit], sums[RightBlit] / samples, maxima[RightBlit],
             sums[Publish] / samples, maxima[Publish], sums[Pace] / samples, maxima[Pace]);
        for (int stage = 0; stage < StageCount; ++stage) {
            sums[stage] = 0.0;
            maxima[stage] = 0.0;
        }
        LOGI("[replay detail] ms avg/max: outside callback %.2f/%.2f (%u intervals), "
             "eye acquire L %.2f/%.2f R %.2f/%.2f, copy submit L %.2f/%.2f R %.2f/%.2f, "
             "publish lock %.2f/%.2f, release %.2f/%.2f, HUD %.2f/%.2f, overlays %.2f/%.2f, "
             "queue signal+lock %.2f/%.2f",
             outsideSamples ? outsideSum / outsideSamples : 0.0, outsideMax, outsideSamples,
             detailSums[0] / samples, detailMax[0], detailSums[2] / samples, detailMax[2],
             detailSums[1] / samples, detailMax[1], detailSums[3] / samples, detailMax[3],
             detailSums[4] / samples, detailMax[4], detailSums[5] / samples, detailMax[5],
             detailSums[6] / samples, detailMax[6], detailSums[7] / samples, detailMax[7],
             detailSums[8] / samples, detailMax[8]);
        for (int i = 0; i < 9; ++i) detailSums[i] = detailMax[i] = 0;
        outsideSum = outsideMax = 0;
        outsideSamples = 0;
        samples = 0;
        reportStart = end;
    }
}

bool StereoReplayVisible() {
    return (StereoMode)g_mode.load(std::memory_order_relaxed) == StereoMode::Replay && AsyncActive() &&
           g_async.shouldRender.load(std::memory_order_relaxed);
}

// ---- frame loop, render-thread side -------------------------------------------------
void StereoOnPresent(const Dx12Frame& f) {
    const StereoMode mode = (StereoMode)g_mode.load(std::memory_order_relaxed);
    if (mode == StereoMode::Off) return;

    IVRBackend* vr = ActiveBackend();
    if (!vr || !vr->IsReady()) return;

    std::lock_guard<std::mutex> g(g_mtx);
    AmdFrameGenProbePresent(mode == StereoMode::Replay);

    if (!g_bound || g_boundDevice != f.device) {
        if (g_boundDevice && g_boundDevice != f.device) ReleaseLocked();
        // Replay mode submits from its own thread only frames the GPU has finished, so the session gets a queue
        // of its own: the runtime's per-frame sync then never waits on the game's queue (AsyncSubmitState).
        if (!vr->BindGraphics(f.device, f.queue, mode == StereoMode::Replay)) return;
        if (!g_blit.Ensure(f.device)) return;
        g_boundDevice = f.device;
        g_bound = true;
        FramePumpSetGpuQueue(f.queue);   // the pump's GpuSync fences this queue between passes
        uint32_t ew = 0, eh = 0;
        vr->GetRecommendedEyeSize(ew, eh);
        LOGI("[stereo] bound: back buffer %ux%u fmt %u, eye target %ux%u",
             f.width, f.height, (unsigned)f.format, ew, eh);
    }

    {
        // A rebuilt quad swapchain must not land inside the XR thread's xrEndFrame.
        std::unique_lock<std::mutex> ag(g_async.mtx, std::defer_lock);
        if (AsyncActive()) ag.lock();
        if (!vr->EnsureQuadSwapchain(f.width, f.height, f.format)) return;
    }

    // There is a live session with graphics bound, so there IS a layer to hang the UI on.
    // hud.cpp only redirects the UI out of the game's frame while this keeps ticking.
    HudNoteSubmitLive();

    // The game's back buffer holds gamma-encoded pixels; every XR swapchain format we pick
    // is read as linear (FLOAT) or hardware-decoded (_SRGB). Let the blit shader convert.
    BlitParams bp;
    bp.linearizeSrc = Cfg().vrColorFix == "none"
                          ? false
                          : (Cfg().vrColorFix == "srgb" || Dx12Blitter::StorageIsGammaEncoded(f.format));

    // Full stereo: two engine passes -> two presents -> one XR frame, in FullPresent.
    if (mode == StereoMode::Full && FramePumpReady()) {
        // [VR] AsyncSubmit (read once): the XR thread starts with the first full-stereo present and
        // owns the runtime's frame loop from then on - no present calls WaitBegin/EndFrame again.
        static const bool s_async = Cfg().vrAsyncSubmit;
        static bool s_started = false;
        if (s_async && !s_started) {
            s_started = true;
            g_frameOpen = false;   // the synchronous path never ran a frame here; nothing is open
            g_async.running.store(true, std::memory_order_release);
            std::thread(AsyncXrLoop, vr).detach();
        }
        if (AsyncActive()) FullPresentAsync(vr, f, bp);
        else FullPresent(vr, f, bp);
        return;
    }
    if (mode == StereoMode::Replay) {
        // The XR thread owns the runtime's frame loop from the first frame shadow recording runs.
        static bool s_started = false;
        if (!s_started && ReplayStereoActive()) {
            s_started = true;
            g_frameOpen = false;
            // Deferred publishing needs the session on its own queue and a fence on the game's. Without either it
            // publishes as full stereo's AsyncSubmit does (the runtime then waits on the game's queue).
            if (vr->HasOwnSubmitQueue() && !g_async.fence &&
                SUCCEEDED(f.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_async.fence)))) {
                vr->SetDeferredRelease(true);
                g_async.deferred = true;
            }
            g_async.running.store(true, std::memory_order_release);
            std::thread(AsyncXrLoop, vr).detach();
            LOGI("[stereo] replay: single-frame stereo - one engine pass per headset frame, the right eye from its "
                 "replay; %s", g_async.deferred
                     ? "frames are released to the headset only once the GPU has finished them (own submit queue)"
                     : "frames are released as soon as they are queued (the runtime waits on the game's queue)");
        }
        if (AsyncActive()) { ReplayPresentAsync(vr, f, bp); return; }
    }
    if (AsyncActive()) return;   // the XR thread owns the frame loop; no second WaitBegin here
    if (mode == StereoMode::Full) {
        static bool s_warned = false;
        if (!s_warned) { s_warned = true; LOGW("[stereo] full: frame pump not armed yet; running debugalt until it is"); }
    }
    const bool wantStereo = mode == StereoMode::DebugAlt || mode == StereoMode::Full;

    const double t0 = NowMs();
    VRFrameInfo fi;
    if (!WaitBegin(vr, fi)) return;   // not running / not visible yet

    VRSubmitLayer layer;
    bool didStereo = false;
    if (wantStereo && fi.shouldRender) {
        PublishEyeRequest(vr, f, fi);
        // What did the game thread render for the frame we are presenting? Oldest first:
        // frames present in the order they were rendered.
        StereoEyeReport rep;
        if (PopReport(rep)) BlitEyeFromReport(vr, f, bp, rep);
        didStereo = g_submitValid[0] && g_submitValid[1];
        if (didStereo) {
            layer.projectionValid = true;
            layer.views[0] = g_submit[0];
            layer.views[1] = g_submit[1];
        }
    } else {
        std::lock_guard<std::mutex> b(g_batonMtx);
        g_reqActive = false;                       // cinema: the game renders mono
        g_repHead = g_repCount = 0;
        g_submitValid[0] = g_submitValid[1] = false;
    }

    // Cinema, and the warm-up frames before both eyes hold content.
    if (!didStereo && fi.shouldRender) {
        if (BlitQuad(vr, f, bp)) layer.quadValid = true;
        layer.quadDistanceM = Cfg().vrCinemaDistance;
        layer.quadWidthM = Cfg().vrCinemaWidth;
    }

    ComposeLayers(vr, f, layer);
    if (!vr->EndFrame(layer)) g_submitFails.fetch_add(1, std::memory_order_relaxed);
    else {
        g_frames.fetch_add(1, std::memory_order_relaxed);
        if (didStereo) {
            g_stereoFrames.fetch_add(1, std::memory_order_relaxed);
            HudNoteStereoFrame();
        }
    }

    g_lastSubmitMs.store((float)(NowMs() - t0), std::memory_order_relaxed);
}

void StereoNoteDesktopPresent() { g_desktopPresents.fetch_add(1, std::memory_order_relaxed); }

void StereoFpsOverlayTick(double nowSeconds) {
    static double lastSample = 0.0;
    static uint64_t lastCount = 0, lastDesktop = 0, lastAmd = 0;
    static char lastLabel[192]{};
    static bool compact = false;
    static bool shortcutDown = false;
    const bool pressed = (GetAsyncKeyState(VK_F8) & 0x8000) &&
                         (GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
                         (GetAsyncKeyState(VK_SHIFT) & 0x8000);
    if (pressed && !shortcutDown) compact = !compact;
    shortcutDown = pressed;
    const StereoMode mode = static_cast<StereoMode>(g_mode.load(std::memory_order_relaxed));
    if (!Cfg().vrShowFpsOverlay || (mode != StereoMode::Full && mode != StereoMode::Replay)) {
        if (lastSample > 0.0) {
            OverlayPublishPose(OverlayHeadsetFps, false, {}, 0.f);
            lastSample = 0.0;
            lastLabel[0] = 0;
        }
        return;
    }

    const bool showHeadsetPanel = Cfg().vrShowHeadsetFpsPanel;
    if (showHeadsetPanel) {
        Pose placement;
        placement.pos = {0.29f, -0.15f, -0.85f};
        placement.valid = true;
        OverlayPublishPose(OverlayHeadsetFps, true, placement, 0.27f, 0.18f);
    } else if (lastLabel[0] != 0) {
        OverlayPublishPose(OverlayHeadsetFps, false, {}, 0.f);
        lastLabel[0] = 0;
    }

    const double elapsed = nowSeconds - lastSample;
    if (lastSample > 0.0 && elapsed < 0.75) return;
    const char* modeName = mode == StereoMode::Replay ? "SINGLE-FRAME" :
                           mode == StereoMode::Full ? "FULL STEREO" : mode == StereoMode::Cinema ? "CINEMA" :
                           mode == StereoMode::DebugAlt ? "ALTERNATE EYE" : "OFF";
    const uint64_t count = g_freshStereoSubmits.load(std::memory_order_relaxed);
    const double fps = lastSample > 0.0 ? (count - lastCount) / elapsed : 0.0;
    const uint64_t desktop = g_desktopPresents.load(std::memory_order_relaxed);
    const double desktopFps = lastSample > 0.0 ? (desktop - lastDesktop) / elapsed : 0.0;
    const auto amd = AmdFrameGenProbeGetStats();
    const bool amdRunning = amd.enabled && !amd.failed && mode == StereoMode::Replay;
    const char* amdState = !amd.enabled ? "OFF" : amd.failed ? "ERROR" : amdRunning ? "ON" : "SINGLEFRAME";
    const double amdRate = amdRunning && lastSample > 0.0 ? (amd.generatedPairs - lastAmd) / elapsed : 0.0;
    lastAmd = amd.generatedPairs;
    lastSample = nowSeconds;
    lastCount = count;
    lastDesktop = desktop;
    IVRBackend* vr = ActiveBackend();
    const float hz = vr ? vr->DisplayRefreshHz() : 0.f;
    wchar_t temp[MAX_PATH]{};
    const DWORD tempSize = GetTempPathW(MAX_PATH, temp);
    if (tempSize > 0 && tempSize < MAX_PATH) {
        const std::wstring file = std::wstring(temp) + L"ERVR-FPS-" + std::to_wstring(GetCurrentProcessId()) + L".txt";
        HANDLE stream = CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (stream != INVALID_HANDLE_VALUE) {
            char values[128];
            const int length = std::snprintf(values, sizeof(values), "%.0f %.0f %.0f|%s|%s|%.0f %s\n",
                                             fps, desktopFps, hz, modeName, compact ? "COMPACT" : "FULL",
                                             amdRate, amdState);
            DWORD written;
            if (length > 0 && length < sizeof(values)) WriteFile(stream, values, static_cast<DWORD>(length), &written, nullptr);
            CloseHandle(stream);
        }
    }

    if (!showHeadsetPanel) return;
    char asw[16] = "UNKNOWN";
    if (!compact && tempSize > 0 && tempSize < MAX_PATH) {
        const std::wstring sample = std::wstring(temp) + L"ERVR-ASW-" + std::to_wstring(GetCurrentProcessId()) + L".txt";
        HANDLE stream = CreateFileW(sample.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (stream != INVALID_HANDLE_VALUE) {
            FILETIME modified{}, current{};
            GetSystemTimeAsFileTime(&current);
            if (GetFileTime(stream, nullptr, nullptr, &modified)) {
                const auto ticks = [](FILETIME t) {
                    return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
                };
                if (ticks(current) >= ticks(modified) && ticks(current) - ticks(modified) < 30000000) {
                    char state[16]{};
                    DWORD read = 0;
                    if (ReadFile(stream, state, sizeof(state) - 1, &read, nullptr)) {
                        if (std::strcmp(state, "NOT SEEN YET") == 0 ||
                            (read == 8 && state[2] == ':' && state[5] == ':' &&
                             std::strspn(state, "0123456789:") == 8)) {
                            std::snprintf(asw, sizeof(asw), "%s", state);
                        }
                    }
                }
            }
            CloseHandle(stream);
        }
    }
    char refresh[24] = "--";
    if (hz > 0.f) std::snprintf(refresh, sizeof(refresh), "%.0f", hz);
    char label[192];
    const char* headsetAmd = mode != StereoMode::Replay && amd.enabled && !amd.failed ? "WAIT" : amdState;
    if (compact) std::snprintf(label, sizeof(label), "%.0f FPS", fps);
    else std::snprintf(label, sizeof(label),
                       "%.0f FPS / %s HZ|ASW LAST ACTIVE: %s|%.0f DESKTOP PRESENTS/S|MODE: %s|AMD TEST %s %.0f GEN/S",
                       fps, refresh, asw, desktopFps, modeName, headsetAmd, amdRate);
    if (std::strcmp(lastLabel, label) == 0) return;
    std::strcpy(lastLabel, label);
    static Canvas canvas;
    static std::vector<uint32_t> pixels;
    CanvasInit();
    // Keep the same swapchain when toggling. The bottom of the compact texture is transparent.
    canvas.Reset(256, 170);
    canvas.Rect(0, 0, 256, compact ? 64 : 170, Col(0x101015, 0.82f));
    constexpr std::string_view shortcut = "CTRL+SHIFT+F8  TOGGLE FPS VIEW";
    CanvasText(canvas, shortcut, 128, 15, TextFit(shortcut, 14.f, 232.f), Col(0xDDDDDD, 1.f));
    std::string_view lines(label);
    int y = 43;
    while (!lines.empty()) {
        const size_t next = lines.find('|');
        const auto line = lines.substr(0, next);
        const float size = y == 43 ? 22.f : 17.f;
        CanvasText(canvas, line, 128, y, TextFit(line, size, 232.f), Col(0xFFFFFF, 1.f));
        if (next == std::string_view::npos) break;
        lines.remove_prefix(next + 1);
        y += 26;
    }
    canvas.EncodeSrgb(pixels, 1.f);
    OverlayPublishImage(OverlayHeadsetFps, canvas.w, canvas.h, pixels);
}

StereoStats StereoGetStats() {
    StereoStats s;
    s.mode = (StereoMode)g_mode.load();
    s.graphicsBound = g_bound;
    s.frames = g_frames.exchange(0);
    s.submitFails = g_submitFails.exchange(0);
    s.blitFails = g_blitFails.exchange(0);
    s.stereoFrames = g_stereoFrames.exchange(0);
    s.eyeBlitL = g_eyeBlits[0].exchange(0);
    s.eyeBlitR = g_eyeBlits[1].exchange(0);
    s.eyeDesync = g_eyeDesync.exchange(0);
    s.lateDrops = g_lateDrops.exchange(0);
    s.hudFrames = g_hudFrames.exchange(0);
    s.monoStalls = g_monoStalls.exchange(0);
    s.lastSubmitMs = g_lastSubmitMs.load();
    s.cropU = g_cropU.load();
    s.cropV = g_cropV.load();
    const long wn = g_waitN.exchange(0);
    const long long wus = g_waitUs.exchange(0), wmax = g_waitMaxUs.exchange(0);
    if (wn > 0) { s.waitFrameMsAvg = (float)wus / 1000.f / (float)wn; s.waitFrameMsMax = (float)wmax / 1000.f; }
    const long long per = g_displayPeriodNs.load();
    if (per > 0) s.headsetHz = (float)(1e9 / (double)per);
    s.asyncSubmit = AsyncActive();
    return s;
}
}
