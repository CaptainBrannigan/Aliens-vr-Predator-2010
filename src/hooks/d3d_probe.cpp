#include "d3d_probe.h"

#include "render_twice_experiment.h"
#include "hud_passes.h"
#include "first_person.h"
#include "quit_hook.h"
#include "xinput_hook.h"
#include "../vr/stereo.h"
#include "../vr/render_size.h"
#include "../core/settings.h"
#include "../core/addresses.h"
#include "../core/log.h"

#include <MinHook.h>
#include <windows.h>
#include <d3d11.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <thread>

namespace avp {
namespace {

constexpr const char* kLog = "avpvr_d3d.log";

// Vtable indices (d3d11.h / dxgi.h declaration order).
constexpr int kCtxDrawIndexed = 12;
constexpr int kCtxDraw = 13;
constexpr int kCtxDrawIndexedInstanced = 20;
constexpr int kCtxDrawInstanced = 21;
constexpr int kCtxRSSetViewports = 44;
constexpr int kCtxRSSetScissorRects = 45;
constexpr int kCtxOMSetRenderTargets = 33;
constexpr int kCtxDrawAuto = 38;
constexpr int kCtxDrawIndexedInstancedIndirect = 39;
constexpr int kCtxDrawInstancedIndirect = 40;
constexpr int kCtxExecuteCommandList = 58;
constexpr int kCtxCopySubresourceRegion = 46;
constexpr int kCtxPSSetShaderResources = 8;
constexpr int kCtxCopyResource = 47;
constexpr int kSwapPresent = 8;

using PFN_DrawIndexed = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using PFN_Draw = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using PFN_DrawIndexedInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using PFN_DrawInstanced = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using PFN_RSSetViewports = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
using PFN_RSSetScissorRects = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*);
using PFN_DrawAuto = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using PFN_DrawIndirect = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using PFN_ExecuteCommandList = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using PFN_CopySubresourceRegion = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT,
                                                           ID3D11Resource*, UINT, const D3D11_BOX*);
using PFN_CopyResource = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
using PFN_PSSetShaderResources = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT,
                                                          ID3D11ShaderResourceView* const*);
using PFN_OMSetRenderTargets = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*,
                                                        ID3D11DepthStencilView*);
using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);

PFN_DrawIndexed g_realDrawIndexed = nullptr;
PFN_Draw g_realDraw = nullptr;
PFN_DrawIndexedInstanced g_realDrawIndexedInstanced = nullptr;
PFN_DrawInstanced g_realDrawInstanced = nullptr;
PFN_RSSetViewports g_realRSSetViewports = nullptr;
PFN_RSSetScissorRects g_realRSSetScissorRects = nullptr;
PFN_OMSetRenderTargets g_realOMSetRenderTargets = nullptr;
PFN_DrawAuto g_realDrawAuto = nullptr;
PFN_DrawIndirect g_realDrawIndexedInstancedIndirect = nullptr;
PFN_DrawIndirect g_realDrawInstancedIndirect = nullptr;
PFN_ExecuteCommandList g_realExecuteCommandList = nullptr;
PFN_CopySubresourceRegion g_realCopySubresourceRegion = nullptr;
PFN_CopyResource g_realCopyResource = nullptr;
PFN_PSSetShaderResources g_realPSSetShaderResources = nullptr;
// Draw kinds not otherwise tracked, and draws from threads other than the presenting one (per second).
std::atomic<uint32_t> g_otherDrawKindsSecond{0}, g_commandListsSecond{0}, g_otherThreadDrawsSecond{0};
DWORD g_presentThread = 0;
PFN_Present g_realPresent = nullptr;

// Per-frame counters (render thread writes; Present snapshots them into the per-second accumulators).
struct Counters
{
    uint32_t draws = 0;
    uint32_t drawsView[3] = {}; // current view 0, 1, other
    uint32_t viewports = 0;
};
Counters g_frame;   // current frame
Counters g_second;  // accumulated over the current second
uint32_t g_framesThisSecond = 0;
DWORD g_secondStart = 0;
int g_viewCountSeen = 0; // view count at the last Present of the second (changes mid-second are noted)
bool g_viewCountChanged = false;

struct SeenViewport
{
    float x, y, w, h;
};
SeenViewport g_seen[32];
int g_seenCount = 0;

// ---- Who issues the draws ----
// Every 32nd draw, the stack is scanned for return addresses into the exe: the first one is the renderer function
// right above D3D (the "direct" caller), and the first one inside the main-loop range is the per-frame call that
// contains the rendering. Histograms are logged once per second, then reset.
constexpr uintptr_t kExeCodeBegin = 0x00401000, kExeCodeEnd = 0x008BC000;
constexpr uintptr_t kMainLoopBegin = 0x00808000, kMainLoopEnd = 0x00814000;
constexpr int kHistSlots = 24;
struct Hist
{
    uint32_t address[kHistSlots] = {};
    uint32_t count[kHistSlots] = {};
    void Add(uint32_t a)
    {
        for (int i = 0; i < kHistSlots; ++i)
        {
            if (address[i] == a || address[i] == 0)
            {
                address[i] = a;
                ++count[i];
                return;
            }
        }
    }
};
Hist g_directCallers, g_loopCallers;
Hist g_unlistedCallers, g_unlistedLoop; // draws outside the listed passes while VR runs
uint32_t g_drawSample = 0;

bool SafeReadStack(uintptr_t a, uint32_t* out)
{
    __try
    {
        *out = *reinterpret_cast<const uint32_t*>(a);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// First exe return address (the renderer function right above D3D) and first main-loop one, into the two histograms.
void SampleCallers(uintptr_t esp, Hist& directHist, Hist& loopHist)
{
    bool haveDirect = false, haveLoop = false;
    for (int i = 0; i < 1024 && !(haveDirect && haveLoop); ++i)
    {
        uint32_t v = 0;
        if (!SafeReadStack(esp + i * 4, &v))
            break;
        if (v < kExeCodeBegin || v >= kExeCodeEnd)
            continue;
        if (!haveDirect)
        {
            directHist.Add(v);
            haveDirect = true;
        }
        if (!haveLoop && v >= kMainLoopBegin && v < kMainLoopEnd)
        {
            loopHist.Add(v);
            haveLoop = true;
        }
    }
}

void SampleDrawCallers(uintptr_t esp) { SampleCallers(esp, g_directCallers, g_loopCallers); }

void LogHist(const char* title, Hist& h)
{
    char line[1024];
    int used = _snprintf_s(line, sizeof(line), _TRUNCATE, "  %s:", title);
    // Highest counts first (selection, small table).
    bool taken[kHistSlots] = {};
    for (int n = 0; n < 10; ++n)
    {
        int best = -1;
        for (int i = 0; i < kHistSlots; ++i)
            if (h.address[i] && !taken[i] && (best < 0 || h.count[i] > h.count[best]))
                best = i;
        if (best < 0)
            break;
        taken[best] = true;
        if (used > 0 && used < static_cast<int>(sizeof(line)))
            used += _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE, " %08X x%u", h.address[best],
                                h.count[best]);
    }
    AVP_LOG(kLog, "%s", line);
    h = Hist{};
}

// ---- VR HUD panel ----
// The HUD is drawn by the GUI pass, Scene_RenderFrame's last call: 00808F31 PUSH 0; CALL FUN_0079C480 (return
// 00808F38), with the 2D renderer reusing the engine's cached full-screen viewport -- the pass itself sets no D3D
// viewport (2026-10-16: a squeeze on RSSetViewports inside the pass never fired). So the pass is detected at draw time:
//   - Frame_RenderScene (0080A440) calls Scene_RenderFrame; its return address 0080A44B sits at a fixed stack slot A
//     for each of the two renders (the game's own, and the right eye's from the Present hook, which runs deeper).
//   - During the GUI call the stack reads [A-12] = 00808F38, [A-8] = 0 (its argument), [A-4] = saved EDI, [A] = 0080A44B.
// A is learned once per render by a stack scan (the game's render: the shallowest match, since stale copies left by the
// right-eye render lie deeper; the right-eye render: the deepest), after that each draw reads three dwords.
// The first GUI draw "latches" the HUD state until ResetHudViewport (after each eye's copy): while the bound render
// target is the eye image (the scene target or back buffer), the game's full-screen viewport (and scissors) are
// squeezed into stereo::HudPanel(). Offscreen targets keep the game's viewport: the motion tracker is drawn into one
// (2026-10-17: squeezing it too left a frozen copy of the tracker -- its new content landed in a corner of the texture,
// the HUD kept showing the never-cleared old content).
constexpr uint32_t kGuiPassReturn = 0x00808F38;
constexpr uint32_t kRenderSceneReturn = 0x0080A44B;
constexpr uint32_t kSceneRenderBegin = 0x00808E00, kSceneRenderEnd = 0x00808F52;

bool g_secondRender = false;      // the right eye's render (stereo.cpp, via SetSecondRender)
bool g_modDraws = false;          // the mod's own draws (SetModDraws)
uintptr_t g_frameSlot[2] = {};    // A per render (0 = not learned)
DWORD g_lastLearn[2] = {};
bool g_hudLatched = false;        // GUI pass reached in the current render
uint32_t g_hudLatches = 0, g_hudLatchesSecond = 0, g_hudSqueezedViewportsSecond = 0;
uint32_t g_passDrawsSecond[kHudPassCount] = {}; // draws per late pass this second (eye renders only)

D3D11_VIEWPORT g_hudOrigViewport{}; // while latched: the viewport the game asked for (unsqueezed)
bool g_hudViewportSqueezed = false; // the bound viewport is the squeezed one
bool g_hudMainTarget = false;       // while latched: the bound render target is the eye image
uint32_t g_hudDrawsMainSecond = 0, g_hudDrawsOffscreenSecond = 0;
D3D11_RECT g_hudOrigScissor{};
bool g_hudScissorSqueezed = false;

bool InSceneRender(uint32_t v) { return v >= kSceneRenderBegin && v < kSceneRenderEnd; }

uintptr_t LearnFrameSlot(uintptr_t esp, bool deepest)
{
    uintptr_t found = 0;
    __try
    {
        const auto* p = reinterpret_cast<const volatile uint32_t*>(esp);
        for (int i = 3; i < 16384; ++i) // up to 64 KB; reading past the stack top ends the scan
        {
            if (p[i] != kRenderSceneReturn)
                continue;
            if (!InSceneRender(p[i - 1]) && !InSceneRender(p[i - 2]) && !InSceneRender(p[i - 3]))
                continue;
            found = esp + i * 4;
            if (deepest)
                break;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return found;
}

int FindPass(int slot, uint32_t returnAddress)
{
    for (int j = 0; j < kHudPassCount; ++j)
        if (kHudPasses[j].slot == slot && kHudPasses[j].returnAddress == returnAddress)
            return j;
    return -1;
}

// The Scene_RenderFrame call running now, as an index into kHudPasses; -1 = none listed; -2 = A doesn't hold
// Frame_RenderScene's return address (not inside Scene_RenderFrame, or A is stale). Slots are checked from A down, so a
// saved register or argument above a later call's return address is seen first (none of those is a code address).
int PassAtSlot(uintptr_t a)
{
    uint32_t ret = 0, v4 = 0, v8 = 0, v12 = 0, v16 = 0;
    if (!SafeReadStack(a, &ret) || ret != kRenderSceneReturn)
        return -2;
    SafeReadStack(a - 4, &v4);
    SafeReadStack(a - 8, &v8);
    SafeReadStack(a - 12, &v12);
    SafeReadStack(a - 16, &v16);
    if (InSceneRender(v4))
        return FindPass(-4, v4); // a call before 00808E93's PUSH EDI
    if (InSceneRender(v8))
        return FindPass(-8, v8);
    if (v8 == 0 && v12 == kGuiPassReturn)
        return kGuiPass;
    if (InSceneRender(v16))
        return FindPass(-16, v16);
    return -1;
}
int CurrentHudPass(uintptr_t esp)
{
    const int r = g_secondRender ? 1 : 0;
    if (g_frameSlot[r])
    {
        const int pass = PassAtSlot(g_frameSlot[r]);
        if (pass != -2)
            return pass;
    }
    // Unknown, or this draw isn't inside Scene_RenderFrame: (re)learn, at most twice a second per render.
    const DWORD now = GetTickCount();
    if (now - g_lastLearn[r] < 500)
        return -1;
    g_lastLearn[r] = now;
    const uintptr_t learned = LearnFrameSlot(esp, r == 1);
    if (!learned || learned == g_frameSlot[r])
        return -1;
    g_frameSlot[r] = learned;
    AVP_LOG(kLog, "HUD: %s render's Frame_RenderScene return slot at %08X", r ? "right-eye" : "game",
            static_cast<unsigned>(learned));
    const int pass = PassAtSlot(learned);
    return pass < 0 ? -1 : pass;
}
bool IsFullTarget(const D3D11_VIEWPORT& v)
{
    return v.TopLeftX == 0.0f && v.TopLeftY == 0.0f &&
           v.Width == static_cast<float>(Global<int>(addr::g_BackBufferWidth)) &&
           v.Height == static_cast<float>(Global<int>(addr::g_BackBufferHeight));
}

void SqueezeViewport(const float* p, D3D11_VIEWPORT& v)
{
    v.TopLeftX += v.Width * p[2];
    v.TopLeftY += v.Height * p[3];
    v.Width *= p[0];
    v.Height *= p[1];
}

void SqueezeRect(const float* p, D3D11_RECT& r)
{
    const float w = static_cast<float>(Global<int>(addr::g_BackBufferWidth));
    const float h = static_cast<float>(Global<int>(addr::g_BackBufferHeight));
    r.left = static_cast<LONG>(std::floor(r.left * p[0] + w * p[2]));
    r.right = static_cast<LONG>(std::ceil(r.right * p[0] + w * p[2]));
    r.top = static_cast<LONG>(std::floor(r.top * p[1] + h * p[3]));
    r.bottom = static_cast<LONG>(std::ceil(r.bottom * p[1] + h * p[3]));
}

bool IsMainTargetView(ID3D11RenderTargetView* rtv)
{
    if (!rtv)
        return false;
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    const auto scene = Global<uintptr_t>(addr::g_SceneTarget), back = Global<uintptr_t>(addr::g_BackBuffer);
    const bool main = res && (reinterpret_cast<uintptr_t>(res) == scene || reinterpret_cast<uintptr_t>(res) == back);
    if (res)
        res->Release();
    return main;
}

// The first few distinct offscreen targets the GUI pass draws into (once each).
void LogOffscreenTarget(ID3D11RenderTargetView* rtv)
{
    static uintptr_t seen[8];
    static int seenCount = 0;
    if (!rtv || seenCount >= 8)
        return;
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    if (!res)
        return;
    const auto key = reinterpret_cast<uintptr_t>(res);
    bool known = false;
    for (int i = 0; i < seenCount && !known; ++i)
        known = seen[i] == key;
    if (!known)
    {
        seen[seenCount++] = key;
        ID3D11Texture2D* tex = nullptr;
        D3D11_TEXTURE2D_DESC d{};
        if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex)
        {
            tex->GetDesc(&d);
            tex->Release();
        }
        AVP_LOG(kLog, "HUD: GUI pass draws into offscreen target %p: %ux%u format %u (game viewport %.0f,%.0f %.0fx%.0f)",
                res, d.Width, d.Height, d.Format, g_hudOrigViewport.TopLeftX, g_hudOrigViewport.TopLeftY,
                g_hudOrigViewport.Width, g_hudOrigViewport.Height);
    }
    res->Release();
}

// While latched: bind the squeezed viewport (eye image, full-screen game viewport) or the game's own.
void ApplyHudViewport(ID3D11DeviceContext* c)
{
    const float* panel = stereo::HudPanel();
    const bool squeeze = panel && g_hudMainTarget && IsFullTarget(g_hudOrigViewport);
    if (squeeze)
    {
        D3D11_VIEWPORT v = g_hudOrigViewport;
        SqueezeViewport(panel, v);
        g_realRSSetViewports(c, 1, &v);
        if (!g_hudViewportSqueezed)
            ++g_hudSqueezedViewportsSecond;
    }
    else if (g_hudViewportSqueezed)
    {
        g_realRSSetViewports(c, 1, &g_hudOrigViewport);
    }
    g_hudViewportSqueezed = squeeze;
}

// ---- Debug: hide a pass's draws (settings DebugHidePass / DebugHideDraw) ----
int g_curPass = -1;          // pass of the previous draw in this eye render
uint32_t g_drawInPass = 0;   // 1-based number of the current draw within its pass
uint32_t g_hiddenSecond = 0; // draws skipped this second

// What a single hidden draw is, so it can be recognised without the debug rows: on each new selection, then every 3 s.
void LogHiddenDraw(ID3D11DeviceContext* c, int pass, int drawNo, UINT count)
{
    static int lastPass = -1, lastDraw = -1;
    static DWORD lastTime = 0;
    const DWORD now = GetTickCount();
    if (pass == lastPass && drawNo == lastDraw && now - lastTime < 3000)
        return;
    lastPass = pass;
    lastDraw = drawNo;
    lastTime = now;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    c->VSGetShader(&vs, nullptr, nullptr);
    c->PSGetShader(&ps, nullptr, nullptr);
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    c->IAGetPrimitiveTopology(&topo);
    D3D11_TEXTURE2D_DESC tex{};
    ID3D11ShaderResourceView* srv = nullptr;
    c->PSGetShaderResources(0, 1, &srv);
    if (srv)
    {
        ID3D11Resource* res = nullptr;
        srv->GetResource(&res);
        ID3D11Texture2D* t2 = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t2))) && t2)
        {
            t2->GetDesc(&tex);
            t2->Release();
        }
        if (res)
            res->Release();
        srv->Release();
    }
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    const bool main = IsMainTargetView(rtv);
    if (rtv)
        rtv->Release();
    UINT n = 1;
    D3D11_VIEWPORT vp{};
    c->RSGetViewports(&n, &vp);
    AVP_LOG(kLog,
            "hidden: pass '%s' draw #%d (%s render): %u indices/vertices, topology %d, VS %p PS %p, PS texture 0 "
            "%ux%u format %u, target %s, viewport %.0f,%.0f %.0fx%.0f",
            HudPassLabel(pass), drawNo, g_secondRender ? "right-eye" : "game", count, topo, vs, ps, tex.Width,
            tex.Height, tex.Format, main ? "eye image" : "offscreen", vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height);
    if (vs)
        vs->Release();
    if (ps)
        ps->Release();
}

// Before every draw while an eye renders: identify the pass, skip the draw if the debug rows say so (returns true),
// count; on the first GUI-pass draw, latch the HUD squeeze.
// Draws outside the listed passes while VR runs: where they come from, which viewports / targets (per second).
uint32_t g_unlistedSecond = 0, g_unlistedOutsideEyeSecond = 0, g_unlistedSample = 0;
struct UnlistedKind
{
    float w, h;
    bool mainTarget, inEyeRender;
    uint32_t count;
};
UnlistedKind g_unlistedKinds[8];
int g_unlistedKindCount = 0;

void NoteUnlistedDraw(ID3D11DeviceContext* c, uintptr_t esp, bool inEye)
{
    ++g_unlistedSecond;
    if (!inEye)
        ++g_unlistedOutsideEyeSecond;
    if ((g_unlistedSample++ & 3) != 0)
        return; // details for every 4th
    SampleCallers(esp, g_unlistedCallers, g_unlistedLoop);
    UINT n = 1;
    D3D11_VIEWPORT vp{};
    c->RSGetViewports(&n, &vp);
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    const bool main = IsMainTargetView(rtv);
    if (rtv)
        rtv->Release();
    for (int i = 0; i < g_unlistedKindCount; ++i)
    {
        UnlistedKind& k = g_unlistedKinds[i];
        if (k.w == vp.Width && k.h == vp.Height && k.mainTarget == main && k.inEyeRender == inEye)
        {
            ++k.count;
            return;
        }
    }
    if (g_unlistedKindCount < 8)
        g_unlistedKinds[g_unlistedKindCount++] = {vp.Width, vp.Height, main, inEye, 1};
}

// ---- The duplicate motion tracker (settings HideDuplicateTracker) ----
// The marine's HUD tracker is 2 draws per frame outside the listed passes (2026-10-17 log: 18 indices with a 512x512
// texture, 6 with a 128x128 one, queued by Scene_RenderFrame's tail call 006EF6A0 -> 006C8810 and flushed by the 2D
// batch). A second, live tracker without the objective arrow -- some other draw sampling the same texture, placed for
// the flat screen -- stayed at its full-screen spot outside the panel; hiding every other draw that samples those
// textures removes exactly it (user-verified). The textures are learned from the HUD's own draws (marine missions only:
// g_PlayerSpecies 2 runs the tracker) and forgotten whenever VR gameplay stops (a level change can reuse the views).
// Which ones are bound is tracked in the PSSetShaderResources hook by pointer, so the per-draw test is one mask check.
constexpr int kTrackedSlots = 8;
ID3D11ShaderResourceView* g_trackerSrv[4] = {}; // compared by address only, never used (no reference held)
int g_trackerSrvCount = 0;
uint32_t g_trackerBoundMask = 0; // PS slots 0-7 currently holding one of them
uint32_t g_trackerHiddenSecond = 0;

bool IsTrackerSrv(ID3D11ShaderResourceView* v)
{
    for (int i = 0; i < g_trackerSrvCount; ++i)
        if (v && g_trackerSrv[i] == v)
            return true;
    return false;
}

void ForgetTrackerTextures()
{
    if (g_trackerSrvCount)
        AVP_LOG(kLog, "TRACKER: forgot %d texture(s)", g_trackerSrvCount);
    g_trackerSrvCount = 0;
    g_trackerBoundMask = 0;
}

void RecomputeTrackerMask(ID3D11DeviceContext* c)
{
    ID3D11ShaderResourceView* srvs[kTrackedSlots] = {};
    c->PSGetShaderResources(0, kTrackedSlots, srvs);
    g_trackerBoundMask = 0;
    for (int s = 0; s < kTrackedSlots; ++s)
    {
        if (IsTrackerSrv(srvs[s]))
            g_trackerBoundMask |= 1u << s;
        if (srvs[s])
            srvs[s]->Release();
    }
}

// At one of the HUD's own tracker draws: remember the texture in slot 0.
void LearnTrackerTexture(ID3D11DeviceContext* c)
{
    if (g_trackerSrvCount >= 4)
        return;
    ID3D11ShaderResourceView* srv = nullptr;
    c->PSGetShaderResources(0, 1, &srv);
    if (!srv)
        return;
    const bool known = IsTrackerSrv(srv);
    if (!known)
    {
        g_trackerSrv[g_trackerSrvCount++] = srv;
        D3D11_TEXTURE2D_DESC d{};
        ID3D11Resource* res = nullptr;
        srv->GetResource(&res);
        ID3D11Texture2D* tex = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex)
        {
            tex->GetDesc(&d);
            tex->Release();
        }
        if (res)
            res->Release();
        AVP_LOG(kLog, "TRACKER: HUD tracker texture %p (%ux%u format %u)", srv, d.Width, d.Height, d.Format);
    }
    srv->Release();
    if (!known)
        RecomputeTrackerMask(c);
}
// ---- Copies into the eye image (scene target / back buffer), per second ----
struct CopyKind
{
    bool region;
    uintptr_t src;
    UINT x, y, srcW, srcH;
    uint32_t count;
};
CopyKind g_copyKinds[8];
int g_copyKindCount = 0;

bool IsMainResource(ID3D11Resource* r)
{
    const auto p = reinterpret_cast<uintptr_t>(r);
    return p && (p == Global<uintptr_t>(addr::g_SceneTarget) || p == Global<uintptr_t>(addr::g_BackBuffer));
}

void NoteCopyIntoMain(bool region, ID3D11Resource* src, UINT x, UINT y)
{
    const auto key = reinterpret_cast<uintptr_t>(src);
    for (int i = 0; i < g_copyKindCount; ++i)
        if (g_copyKinds[i].region == region && g_copyKinds[i].src == key && g_copyKinds[i].x == x && g_copyKinds[i].y == y)
        {
            ++g_copyKinds[i].count;
            return;
        }
    if (g_copyKindCount >= 8)
        return;
    D3D11_TEXTURE2D_DESC d{};
    ID3D11Texture2D* tex = nullptr;
    if (src && SUCCEEDED(src->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex))) && tex)
    {
        tex->GetDesc(&d);
        tex->Release();
    }
    g_copyKinds[g_copyKindCount++] = {region, key, x, y, d.Width, d.Height, 1};
}

// ---- The GUI pass's draws, logged whenever their make-up changes (game render only) ----
// For recognising HUD elements by signature rather than draw number (the reticle moved from the 9th to the 1st draw
// between 2026-10-17 and -18). 2026-10-18: all 2D quads (no depth test, no bone buffer), text in one big draw.
constexpr UINT kBoneBufferBytes = 6288; // hooks/first_person.cpp
constexpr int kGuiSigMax = 32;

struct GuiDrawSig
{
    UINT count;
    int topology;
    void* vs;
    void* ps;
    UINT texW, texH;
    bool depth, skinned, mainTarget;
    float vpW, vpH;
};
GuiDrawSig g_guiSig[kGuiSigMax];
int g_guiSigCount = 0, g_guiDrawsThisFrame = 0;

void NoteGuiDraw(ID3D11DeviceContext* c, UINT count)
{
    ++g_guiDrawsThisFrame;
    GuiDrawSig s{};
    s.count = count;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    c->IAGetPrimitiveTopology(&topo);
    s.topology = topo;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    c->VSGetShader(&vs, nullptr, nullptr);
    c->PSGetShader(&ps, nullptr, nullptr);
    s.vs = vs; // compared / logged by address only
    s.ps = ps;
    if (vs)
        vs->Release();
    if (ps)
        ps->Release();
    ID3D11ShaderResourceView* srv = nullptr;
    c->PSGetShaderResources(0, 1, &srv);
    if (srv)
    {
        ID3D11Resource* res = nullptr;
        srv->GetResource(&res);
        ID3D11Texture2D* t2 = nullptr;
        if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t2))) && t2)
        {
            D3D11_TEXTURE2D_DESC d{};
            t2->GetDesc(&d);
            s.texW = d.Width;
            s.texH = d.Height;
            t2->Release();
        }
        if (res)
            res->Release();
        srv->Release();
    }
    ID3D11DepthStencilState* dss = nullptr;
    UINT ref = 0;
    c->OMGetDepthStencilState(&dss, &ref);
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    c->OMGetRenderTargets(1, &rtv, &dsv);
    if (dss)
    {
        D3D11_DEPTH_STENCIL_DESC d{};
        dss->GetDesc(&d);
        s.depth = d.DepthEnable && dsv;
        dss->Release();
    }
    s.mainTarget = IsMainTargetView(rtv);
    if (rtv)
        rtv->Release();
    if (dsv)
        dsv->Release();
    ID3D11Buffer* cb = nullptr;
    c->VSGetConstantBuffers(5, 1, &cb);
    if (cb)
    {
        D3D11_BUFFER_DESC d{};
        cb->GetDesc(&d);
        s.skinned = d.ByteWidth == kBoneBufferBytes;
        cb->Release();
    }
    UINT n = 1;
    D3D11_VIEWPORT vp{};
    c->RSGetViewports(&n, &vp);
    s.vpW = vp.Width;
    s.vpH = vp.Height;
    if (g_guiSigCount < kGuiSigMax)
        g_guiSig[g_guiSigCount++] = s;
}

// At Present: log the game render's GUI draws when their make-up (shaders, textures, states -- not counts) changed.
void EndGuiFrame()
{
    static uint64_t lastKey = 0;
    static int logs = 0;
    static DWORD lastLog = 0;
    uint64_t key = 1469598103934665603ull;
    auto mix = [&key](uint64_t v) { key = (key ^ v) * 1099511628211ull; };
    for (int i = 0; i < g_guiSigCount; ++i)
    {
        const GuiDrawSig& s = g_guiSig[i];
        mix(reinterpret_cast<uintptr_t>(s.vs));
        mix(reinterpret_cast<uintptr_t>(s.ps));
        mix((static_cast<uint64_t>(s.texW) << 32) | s.texH);
        mix(s.topology | (s.depth ? 0x100 : 0) | (s.skinned ? 0x200 : 0) | (s.mainTarget ? 0x400 : 0));
    }
    const DWORD now = GetTickCount();
    if (g_guiSigCount && key != lastKey && logs < 300 && now - lastLog >= 250)
    {
        lastKey = key;
        lastLog = now;
        ++logs;
        AVP_LOG(kLog, "GUI pass draws (game render): %d", g_guiDrawsThisFrame);
        for (int i = 0; i < g_guiSigCount; ++i)
        {
            const GuiDrawSig& s = g_guiSig[i];
            AVP_LOG(kLog,
                    "  #%d: %u, topology %d, VS %p PS %p, texture 0 %ux%u, depth %d, skinned %d, target %s, "
                    "viewport %.0fx%.0f",
                    i + 1, s.count, s.topology, s.vs, s.ps, s.texW, s.texH, s.depth, s.skinned,
                    s.mainTarget ? "eye image" : "offscreen", s.vpW, s.vpH);
        }
    }
    g_guiSigCount = 0;
    g_guiDrawsThisFrame = 0;
}

// ---- What one eye drew and the other didn't (left-eye-only effects such as blood; game render vs the right eye's) ----
// Each eye render's draws as (pass, index count, PS texture 0, the game function that issued it). After the right eye's
// render the two lists are matched up and what's left over is logged: each kind once, when first seen, and how often
// each came up in a summary every 30 s, most frequent first. A draw found in both eyes with a different texture is
// logged as that. (2026-11-02: the per-pass counts this replaces hit their 400-line cap within minutes, on a pair of
// left-only quads present every frame.) Each eye culls for itself, so a few one-eye draws in the 3D passes are normal.
// Each draw keeps the first few exe return addresses on its stack (the game functions that issued it, nearest first;
// a stack scan, so a stale value can slip in), logged with each new kind (2026-11-04: a left-only particle batch, blood
// on the ground, was found in the late scene pass but its emitter couldn't be told apart statically).
// A kind = side, pass, texture and the issuing function (not the index count: culling and particle batches change it
// every frame; 2026-11-08 a table keyed by count filled with culling noise in 2.5 minutes), with the counts' range.
// "alone" = frames where the other eye made no draw at all from that function with that pass and texture: the mark of
// something not rendered in one eye (culling noise has the same kind in both eyes). Kinds unseen for a summary period
// are dropped, so the table never stays full.
constexpr int kEyeDrawMax = 4096;
constexpr int kEyeKindMax = 512;
constexpr int kEyeSummaryLines = 20;
constexpr DWORD kEyeSummaryMs = 30000;
constexpr int kEyeChainDepth = 6;
constexpr int kEyeChainScan = 384; // stack dwords scanned
struct EyeDraw
{
    uint32_t pass, count;
    ID3D11ShaderResourceView* srv; // a reference held until CompareEyes
    uint32_t chain[kEyeChainDepth];
};
EyeDraw g_eyeDraws[2][kEyeDrawMax];
int g_eyeDrawCount[2] = {};
ID3D11ShaderResourceView* g_srv0 = nullptr; // PS slot 0 as last bound (Hook_PSSetShaderResources), compared only

enum EyeSide : uint32_t
{
    kLeftOnly,
    kRightOnly,
    kTextureDiffers,
};
struct EyeKind
{
    uint32_t side, pass;
    uintptr_t srv;               // left's, or the only one's
    uint32_t caller;             // chain[0]
    uint32_t minCount, maxCount; // since the last summary
    uint32_t frames;             // since the last summary
    uint32_t alone; // of those, frames the other eye had nothing from the caller (pass and texture alike)
};
EyeKind g_eyeKinds[kEyeKindMax];
int g_eyeKindCount = 0;

// Exe return addresses from esp up, within this thread's stack (no reads past its base).
void CaptureChain(uintptr_t esp, uint32_t* chain)
{
    std::memset(chain, 0, sizeof(uint32_t) * kEyeChainDepth);
    const uintptr_t base = reinterpret_cast<uintptr_t>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
    int n = 0;
    for (int i = 0; i < kEyeChainScan && n < kEyeChainDepth; ++i)
    {
        const uintptr_t a = esp + i * 4;
        if (a + 4 > base)
            break;
        const uint32_t v = *reinterpret_cast<const uint32_t*>(a);
        if (v >= kExeCodeBegin && v < kExeCodeEnd)
            chain[n++] = v;
    }
}

// ---- Particle emitters drawn in one eye only (2026-11-09) ----
// The acid of a dissolving Alien (and blood on the ground) is a particle manager draw the right eye's render never
// makes: 00666450 (the draw at 006682B3) <- 00600840 (returns to 00600872) <- 00604CD0 (the group draw, returns to
// 00604DD7) <- 006013C0 (the emitter's draw, vtable 008CFB6C slot 1) <- 00606DA0's loop. Statically every gate on that
// path reads state shared by both renders (the visibility masks are cached per g_FrameCounter), so the gate that fails
// is read live: at each such draw the group is the ESI 00600840 saved, 0x14 above its 00600872 return slot (with
// 00604DD7 at +0x18), and the owner (what View_ComputeVisibilityMask tests) is the group's first field. Per eye the
// drawn groups are kept; a group drawn in one eye only gets its gates logged as they were at that draw and after the
// right eye's render. Owner: +0x04 state, +0x14 flags (bit per view, 0x20 = skip the zone test), +0x16 / +0x17 the
// cached visibility masks (fine / coarse), +0x44 their frame, +0x104 flags (0x20 skips the draw), +0x108 groups.
// Group: +0x68 count, +0x70 / +0x74 must be set, +0x74 = material (+0x50 type, 0xB = deferred; +0x84 != -1; +0x8C).
struct EmitterGates
{
    uint32_t frame; // g_FrameCounter when read
    uint32_t ownerVtbl, state, flags14, masks, maskFrame, flags104, groups;
    uint32_t count, f70, material, matType, mat84, mat8C;
    float fade[4]; // material +0x70 / +0x74 near fade, +0x78 / +0x7C far fade (distance from the eye, per particle)
};
struct EmitterDraw
{
    uintptr_t group, owner;
    uint32_t indices; // this eye's draws of the group, summed
    EmitterGates atDraw;
};
constexpr int kEmitterMax = 256;
EmitterDraw g_emitterDraws[2][kEmitterMax];
int g_emitterCount[2] = {};

uint32_t ReadU32(uintptr_t a) { return *reinterpret_cast<const uint32_t*>(a); }

bool ReadEmitterGates(uintptr_t group, uintptr_t owner, EmitterGates* g)
{
    __try
    {
        g->frame = static_cast<uint32_t>(Global<int>(addr::g_FrameCounter));
        g->ownerVtbl = ReadU32(owner);
        g->state = ReadU32(owner + 0x04);
        g->flags14 = *reinterpret_cast<const uint16_t*>(owner + 0x14);
        g->masks = *reinterpret_cast<const uint16_t*>(owner + 0x16); // low byte +0x16, high byte +0x17
        g->maskFrame = ReadU32(owner + 0x44);
        g->flags104 = ReadU32(owner + 0x104);
        g->groups = ReadU32(owner + 0x108);
        g->count = ReadU32(group + 0x68);
        g->f70 = ReadU32(group + 0x70);
        g->material = ReadU32(group + 0x74);
        g->matType = g->mat84 = g->mat8C = 0;
        g->fade[0] = g->fade[1] = g->fade[2] = g->fade[3] = 0.0f;
        if (g->material)
        {
            g->matType = ReadU32(g->material + 0x50);
            g->mat84 = ReadU32(g->material + 0x84);
            g->mat8C = ReadU32(g->material + 0x8C);
            for (int i = 0; i < 4; ++i)
                g->fade[i] = *reinterpret_cast<const float*>(g->material + 0x70 + 4 * i);
        }
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool ReadOwner(uintptr_t group, uintptr_t* owner)
{
    __try
    {
        *owner = ReadU32(group);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void NoteEmitterDraw(uintptr_t esp, uint32_t count)
{
    const uintptr_t base = reinterpret_cast<uintptr_t>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
    for (int i = 0; i < kEyeChainScan; ++i)
    {
        const uintptr_t a = esp + i * 4;
        if (a + 0x1C > base)
            return;
        if (ReadU32(a) != 0x00600872)
            continue;
        if (ReadU32(a + 0x18) != 0x00604DD7)
            return; // not the group draw's frame
        const uintptr_t group = ReadU32(a + 0x14);
        const int eye = g_secondRender ? 1 : 0;
        for (int k = 0; k < g_emitterCount[eye]; ++k)
            if (g_emitterDraws[eye][k].group == group)
            {
                g_emitterDraws[eye][k].indices += count; // a group can take several draws
                return;
            }
        uintptr_t owner = 0;
        if (g_emitterCount[eye] >= kEmitterMax || group < 0x10000 || !ReadOwner(group, &owner) || owner < 0x10000)
            return;
        EmitterDraw& d = g_emitterDraws[eye][g_emitterCount[eye]];
        if (!ReadEmitterGates(group, owner, &d.atDraw))
            return;
        d.group = group;
        d.owner = owner;
        d.indices = count;
        ++g_emitterCount[eye];
        return;
    }
}

void GatesText(const EmitterGates& g, char* out, size_t n)
{
    _snprintf_s(out, n, _TRUNCATE,
                "frame %u: owner vtbl %08X state %u flags14 %04X masks fine %02X coarse %02X (frame %u) flags104 %08X "
                "groups %08X; group count %u +70 %08X material %08X (type %u, +84 %08X, +8C %08X, fades near %.1f..%.1f "
                "far %.1f..%.1f)",
                g.frame, g.ownerVtbl, g.state, g.flags14, g.masks & 0xFF, g.masks >> 8, g.maskFrame, g.flags104,
                g.groups, g.count, g.f70, g.material, g.matType, g.mat84, g.mat8C, g.fade[0], g.fade[1], g.fade[2],
                g.fade[3]);
}

// After the right eye's render: the groups drawn in one eye only. And as a baseline, each particle material the first
// time a group of it is drawn in both eyes (2026-11-09: so a machine where the acid shows in both eyes logs what its
// gates look like when it works; the material's type and +8C flags are game data, alike on every machine).
void CompareEmitters()
{
    static DWORD lastLog = 0;
    static int logged = 0;
    static uintptr_t baselined[128];
    static int baselinedCount = 0;
    const DWORD now = GetTickCount();
    for (int k = 0; k < g_emitterCount[0]; ++k)
    {
        const EmitterDraw& d = g_emitterDraws[0][k];
        const EmitterDraw* r = nullptr;
        for (int m = 0; m < g_emitterCount[1] && !r; ++m)
            if (g_emitterDraws[1][m].group == d.group)
                r = &g_emitterDraws[1][m];
        const uintptr_t material = d.atDraw.material;
        if (!r || baselinedCount >= 128)
            continue;
        bool seen = false;
        for (int b = 0; b < baselinedCount && !seen; ++b)
            seen = baselined[b] == material;
        if (seen)
            continue;
        baselined[baselinedCount++] = material;
        char a[320], b[320];
        GatesText(d.atDraw, a, sizeof(a));
        GatesText(r->atDraw, b, sizeof(b));
        AVP_LOG(kLog, "particle material %08X first drawn in both eyes (group %08X): left %u indices, right %u", material,
                d.group, d.indices, r->indices);
        AVP_LOG(kLog, "    left draw %s", a);
        AVP_LOG(kLog, "    right draw %s", b);
    }
    for (int e = 0; e < 2; ++e)
    {
        for (int k = 0; k < g_emitterCount[e]; ++k)
        {
            const EmitterDraw& d = g_emitterDraws[e][k];
            bool inOther = false;
            for (int m = 0; m < g_emitterCount[1 - e] && !inOther; ++m)
                inOther = g_emitterDraws[1 - e][m].group == d.group;
            if (inOther)
                continue;
            // The first 40, then one a second.
            if (logged >= 40 && now - lastLog < 1000)
                continue;
            EmitterGates after{};
            const bool ok = ReadEmitterGates(d.group, d.owner, &after);
            char a[320], b[320];
            GatesText(d.atDraw, a, sizeof(a));
            if (ok)
                GatesText(after, b, sizeof(b));
            else
                _snprintf_s(b, sizeof(b), _TRUNCATE, "unreadable");
            AVP_LOG(kLog, "particle group %08X (owner %08X) drawn in the %s eye only (%u indices): at its draw %s",
                    d.group, d.owner, e == 0 ? "left" : "right", d.indices, a);
            AVP_LOG(kLog, "    after the right eye's render %s", b);
            ++logged;
            lastLog = now;
        }
    }
    g_emitterCount[0] = g_emitterCount[1] = 0;
}

void NoteEyeDraw(uint32_t pass, uint32_t count, uintptr_t esp)
{
    const int eye = g_secondRender ? 1 : 0;
    uint32_t chain[kEyeChainDepth];
    CaptureChain(esp, chain);
    // The particle draw's own call site (inside 00666450): only then the deeper scan for its group (most draws aren't).
    if (chain[0] == 0x006682B3)
        NoteEmitterDraw(esp, count);
    if (g_eyeDrawCount[eye] >= kEyeDrawMax)
        return;
    if (g_srv0)
        g_srv0->AddRef(); // bound right now, so alive
    EyeDraw& d = g_eyeDraws[eye][g_eyeDrawCount[eye]++];
    d.pass = pass;
    d.count = count;
    d.srv = g_srv0;
    std::memcpy(d.chain, chain, sizeof(chain));
}

void ChainText(const uint32_t* chain, char* out, size_t n)
{
    int used = _snprintf_s(out, n, _TRUNCATE, "drawn from");
    for (int i = 0; i < kEyeChainDepth && chain[i] && used >= 0 && static_cast<size_t>(used) < n; ++i)
        used += _snprintf_s(out + used, n - used, _TRUNCATE, " %08X", chain[i]);
}

// Draws are matched across the eyes on pass, count and texture (not the caller: a stale stack value can differ).
bool EyeDrawLess(const EyeDraw& a, const EyeDraw& b)
{
    if (a.pass != b.pass)
        return a.pass < b.pass;
    if (a.count != b.count)
        return a.count < b.count;
    return reinterpret_cast<uintptr_t>(a.srv) < reinterpret_cast<uintptr_t>(b.srv);
}

// (pass, texture, caller) of each draw of one eye, sorted: does the other eye have any draw from there?
struct EyeSource
{
    uint32_t pass;
    uintptr_t srv;
    uint32_t caller;
    bool operator<(const EyeSource& o) const
    {
        if (pass != o.pass)
            return pass < o.pass;
        if (srv != o.srv)
            return srv < o.srv;
        return caller < o.caller;
    }
};
EyeSource g_eyeSources[2][kEyeDrawMax];

bool EyeHasSource(int eye, const EyeDraw& d)
{
    const EyeSource key{d.pass, reinterpret_cast<uintptr_t>(d.srv), d.chain[0]};
    return std::binary_search(g_eyeSources[eye], g_eyeSources[eye] + g_eyeDrawCount[eye], key);
}

void TextureText(ID3D11ShaderResourceView* v, char* out, size_t n)
{
    _snprintf_s(out, n, _TRUNCATE, "none");
    if (!v)
        return;
    ID3D11Resource* res = nullptr;
    v->GetResource(&res);
    ID3D11Texture2D* t = nullptr;
    if (res && SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t))) && t)
    {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        _snprintf_s(out, n, _TRUNCATE, "%ux%u format %u (%p)", d.Width, d.Height, d.Format, v);
        t->Release();
    }
    else
        _snprintf_s(out, n, _TRUNCATE, "not 2D (%p)", v);
    if (res)
        res->Release();
}

const char* EyeSideName(uint32_t side)
{
    return side == kLeftOnly ? "left eye only" : side == kRightOnly ? "right eye only" : "both eyes, textures differ";
}

void NoteEyeKind(uint32_t side, const EyeDraw& d, const EyeDraw* other, bool alone)
{
    const uintptr_t srv = reinterpret_cast<uintptr_t>(d.srv);
    for (int i = 0; i < g_eyeKindCount; ++i)
    {
        EyeKind& k = g_eyeKinds[i];
        if (k.side == side && k.pass == d.pass && k.srv == srv && k.caller == d.chain[0])
        {
            if (!k.frames || d.count < k.minCount)
                k.minCount = d.count;
            if (!k.frames || d.count > k.maxCount)
                k.maxCount = d.count;
            ++k.frames;
            k.alone += alone ? 1 : 0;
            return;
        }
    }
    if (g_eyeKindCount >= kEyeKindMax)
    {
        static DWORD lastFull = 0;
        const DWORD now = GetTickCount();
        if (now - lastFull >= kEyeSummaryMs)
        {
            AVP_LOG(kLog, "one-eye draws: %d kinds tracked, new ones skipped until the next summary drops unseen ones",
                    kEyeKindMax);
            lastFull = now;
        }
        return;
    }
    g_eyeKinds[g_eyeKindCount++] = {side, d.pass, srv, d.chain[0], d.count, d.count, 1, alone ? 1u : 0u};
    char tex[96], tex2[96], chain[96];
    TextureText(d.srv, tex, sizeof(tex));
    ChainText(d.chain, chain, sizeof(chain));
    if (other)
    {
        TextureText(other->srv, tex2, sizeof(tex2));
        char chain2[96];
        ChainText(other->chain, chain2, sizeof(chain2));
        AVP_LOG(kLog, "one-eye draw (new): %s, pass '%s', %u indices: left texture %s, right %s; left %s, right %s",
                EyeSideName(side), HudPassLabel(static_cast<int>(d.pass)), d.count, tex, tex2, chain, chain2);
    }
    else
        AVP_LOG(kLog, "one-eye draw (new): %s%s, pass '%s', %u indices, texture %s, %s", EyeSideName(side),
                alone ? " (nothing from there in the other eye)" : "", HudPassLabel(static_cast<int>(d.pass)),
                d.count, tex, chain);
}

// After the right eye's render.
void CompareEyes()
{
    CompareEmitters();
    static int unmatched[2][kEyeDrawMax];
    int unmatchedCount[2] = {};
    for (int e = 0; e < 2; ++e)
    {
        std::sort(g_eyeDraws[e], g_eyeDraws[e] + g_eyeDrawCount[e], EyeDrawLess);
        for (int k = 0; k < g_eyeDrawCount[e]; ++k)
        {
            const EyeDraw& d = g_eyeDraws[e][k];
            g_eyeSources[e][k] = {d.pass, reinterpret_cast<uintptr_t>(d.srv), d.chain[0]};
        }
        std::sort(g_eyeSources[e], g_eyeSources[e] + g_eyeDrawCount[e]);
    }
    int i = 0, j = 0;
    while (i < g_eyeDrawCount[0] || j < g_eyeDrawCount[1])
    {
        if (j >= g_eyeDrawCount[1] || (i < g_eyeDrawCount[0] && EyeDrawLess(g_eyeDraws[0][i], g_eyeDraws[1][j])))
            unmatched[0][unmatchedCount[0]++] = i++;
        else if (i >= g_eyeDrawCount[0] || EyeDrawLess(g_eyeDraws[1][j], g_eyeDraws[0][i]))
            unmatched[1][unmatchedCount[1]++] = j++;
        else
            ++i, ++j;
    }
    // The same draw in both eyes with another texture (pass and size alike), else one eye's alone.
    static bool paired[kEyeDrawMax];
    std::memset(paired, 0, sizeof(bool) * unmatchedCount[1]);
    for (int a = 0; a < unmatchedCount[0]; ++a)
    {
        const EyeDraw& l = g_eyeDraws[0][unmatched[0][a]];
        const EyeDraw* match = nullptr;
        for (int b = 0; b < unmatchedCount[1] && !match; ++b)
        {
            const EyeDraw& r = g_eyeDraws[1][unmatched[1][b]];
            if (!paired[b] && r.pass == l.pass && r.count == l.count)
            {
                paired[b] = true;
                match = &r;
            }
        }
        NoteEyeKind(match ? kTextureDiffers : kLeftOnly, l, match, !match && !EyeHasSource(1, l));
    }
    for (int b = 0; b < unmatchedCount[1]; ++b)
        if (!paired[b])
        {
            const EyeDraw& r = g_eyeDraws[1][unmatched[1][b]];
            NoteEyeKind(kRightOnly, r, nullptr, !EyeHasSource(0, r));
        }

    static DWORD lastSummary = GetTickCount();
    static uint32_t frames = 0;
    ++frames;
    const DWORD now = GetTickCount();
    if (now - lastSummary >= kEyeSummaryMs)
    {
        lastSummary = now;
        int lines = 0, kinds = 0;
        for (int k = 0; k < g_eyeKindCount; ++k)
            kinds += g_eyeKinds[k].frames ? 1 : 0;
        if (kinds)
            AVP_LOG(kLog, "one-eye draws, last 30 s (%u frames compared): %d kind(s), most frequent first", frames,
                    kinds);
        // The most frequent first (selection over a small table).
        static bool shown[kEyeKindMax];
        std::memset(shown, 0, sizeof(bool) * g_eyeKindCount);
        for (; lines < kEyeSummaryLines; ++lines)
        {
            int best = -1;
            for (int k = 0; k < g_eyeKindCount; ++k)
                if (!shown[k] && g_eyeKinds[k].frames && (best < 0 || g_eyeKinds[k].frames > g_eyeKinds[best].frames))
                    best = k;
            if (best < 0)
                break;
            shown[best] = true;
            const EyeKind& e = g_eyeKinds[best];
            AVP_LOG(kLog,
                    "  %s, pass '%s', %u-%u indices, texture %p, from %08X: %u frames (%u with nothing from there in "
                    "the other eye)",
                    EyeSideName(e.side), HudPassLabel(static_cast<int>(e.pass)), e.minCount, e.maxCount,
                    reinterpret_cast<void*>(e.srv), e.caller, e.frames, e.alone);
        }
        // Kinds unseen in this period are dropped (their slots reused); the rest start counting again.
        int kept = 0;
        for (int k = 0; k < g_eyeKindCount; ++k)
            if (g_eyeKinds[k].frames)
            {
                g_eyeKinds[kept] = g_eyeKinds[k];
                g_eyeKinds[kept].frames = g_eyeKinds[kept].alone = 0;
                ++kept;
            }
        g_eyeKindCount = kept;
        frames = 0;
    }
    for (int e = 0; e < 2; ++e)
    {
        for (int k = 0; k < g_eyeDrawCount[e]; ++k)
            if (g_eyeDraws[e][k].srv)
                g_eyeDraws[e][k].srv->Release();
        g_eyeDrawCount[e] = 0;
    }
}

bool HudBeforeDraw(ID3D11DeviceContext* c, uintptr_t esp, UINT count, UINT start, INT base)
{
    const bool inEye = stereo::InEyeRender();
    if (!inEye && !stereo::StereoActive())
    {
        if (g_trackerSrvCount)
            ForgetTrackerTextures(); // VR gameplay stopped (menu, loading): the next level has new textures
        return false;
    }
    // Marine reticle (setting HideMarineReticle): through the HUD's own switches. No draw number can find it: the GUI
    // pass batches by texture, its 8-28 draws change with what's on the HUD, and the reticle shares a batch with others
    // (live 2026-11-01: #9, 108 indices with the pistol; #7, 114 with the pulse rifle). The game sets these back every
    // update, hence each draw.
    if (settings::HideMarineReticle() && Global<int>(addr::g_PlayerSpecies) == 2)
    {
        Global<uint8_t>(addr::cvar_HudShowCrosshair) = 0;
        Global<uint8_t>(addr::cvar_HudShowWeaponAccuracy) = 0;
    }
    const int pass = inEye ? CurrentHudPass(esp) : -1;
    const int passKey = pass >= 0 ? pass : kHidePassUnlisted;
    if (inEye)
        NoteEyeDraw(static_cast<uint32_t>(passKey), count, esp);
    if (passKey != g_curPass)
    {
        g_curPass = passKey;
        g_drawInPass = 0;
    }
    ++g_drawInPass;
    if (pass >= 0)
        ++g_passDrawsSecond[pass];
    else
        NoteUnlistedDraw(c, esp, inEye);
    if (pass == kGuiPass && !g_secondRender)
        NoteGuiDraw(c, count);
    if (inEye)
        fp::OnDraw(c, pass, g_drawInPass, count, start, base, g_secondRender);

    if (settings::HideDuplicateTracker() && Global<int>(addr::g_PlayerSpecies) == 2)
    {
        if (pass < 0 && inEye)
            LearnTrackerTexture(c); // the HUD's own tracker draws (kept)
        else if (g_trackerBoundMask)
        {
            ++g_trackerHiddenSecond;
            return true; // the duplicate
        }
    }
    else if (g_trackerSrvCount)
    {
        ForgetTrackerTextures();
    }

    const int hidePass = settings::DebugHidePass();
    if (hidePass >= 0 && passKey == hidePass)
    {
        const int hideDraw = settings::DebugHideDraw();
        if (hideDraw == 0 || g_drawInPass == static_cast<uint32_t>(hideDraw))
        {
            ++g_hiddenSecond;
            if (hideDraw != 0)
                LogHiddenDraw(c, passKey, hideDraw, count);
            return true;
        }
    }

    if (!inEye)
        return false;
    if (g_hudLatched)
    {
        ++(g_hudMainTarget ? g_hudDrawsMainSecond : g_hudDrawsOffscreenSecond);
        return false;
    }
    if (pass != kGuiPass || !stereo::HudPanel())
        return false;
    g_hudLatched = true;
    ++g_hudLatchesSecond;
    UINT n = 1;
    c->RSGetViewports(&n, &g_hudOrigViewport);
    ID3D11RenderTargetView* rtv = nullptr;
    c->OMGetRenderTargets(1, &rtv, nullptr);
    g_hudMainTarget = IsMainTargetView(rtv);
    if (!g_hudMainTarget)
        LogOffscreenTarget(rtv);
    if (rtv)
        rtv->Release();
    if (g_hudLatches++ < 6)
        AVP_LOG(kLog, "HUD: GUI pass reached (%s render), viewport %.0f,%.0f %.0fx%.0f, target %s",
                g_secondRender ? "right-eye" : "game", g_hudOrigViewport.TopLeftX, g_hudOrigViewport.TopLeftY,
                g_hudOrigViewport.Width, g_hudOrigViewport.Height, g_hudMainTarget ? "eye image" : "offscreen");
    ApplyHudViewport(c);
    ++(g_hudMainTarget ? g_hudDrawsMainSecond : g_hudDrawsOffscreenSecond);
    return false;
}
void STDMETHODCALLTYPE Hook_OMSetRenderTargets(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs,
                                               ID3D11DepthStencilView* dsv)
{
    g_realOMSetRenderTargets(c, n, rtvs, dsv);
    if (!g_hudLatched)
        return;
    ID3D11RenderTargetView* rtv = n > 0 && rtvs ? rtvs[0] : nullptr;
    g_hudMainTarget = IsMainTargetView(rtv);
    if (!g_hudMainTarget)
        LogOffscreenTarget(rtv);
    ApplyHudViewport(c);
}
// true = skip the draw (debug hide)
inline bool CountDraw(ID3D11DeviceContext* c, uintptr_t esp, UINT count, UINT start = 0, INT base = 0)
{
    if (g_modDraws)
        return false; // the mod's own (vr/opaque_pass.cpp): never counted or hidden
    if (g_presentThread && GetCurrentThreadId() != g_presentThread)
    {
        g_otherThreadDrawsSecond.fetch_add(1, std::memory_order_relaxed);
        return false; // only the presenting thread's draws are counted / squeezed / hidden
    }
    ++g_frame.draws;
    const int view = Global<int>(addr::g_CurViewIndex);
    ++g_frame.drawsView[view == 0 ? 0 : view == 1 ? 1 : 2];
    if ((++g_drawSample & 31) == 0)
        SampleDrawCallers(esp);
    return HudBeforeDraw(c, esp, count, start, base);
}

#define DRAW_ESP reinterpret_cast<uintptr_t>(_AddressOfReturnAddress())

void STDMETHODCALLTYPE Hook_DrawIndexed(ID3D11DeviceContext* c, UINT count, UINT start, INT base)
{
    if (!CountDraw(c, DRAW_ESP, count, start, base))
        g_realDrawIndexed(c, count, start, base);
}
void STDMETHODCALLTYPE Hook_Draw(ID3D11DeviceContext* c, UINT count, UINT start)
{
    if (!CountDraw(c, DRAW_ESP, count))
        g_realDraw(c, count, start);
}
void STDMETHODCALLTYPE Hook_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f)
{
    if (!CountDraw(c, DRAW_ESP, a, d, e))
        g_realDrawIndexedInstanced(c, a, b, d, e, f);
}
void STDMETHODCALLTYPE Hook_DrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e)
{
    if (!CountDraw(c, DRAW_ESP, a))
        g_realDrawInstanced(c, a, b, d, e);
}

void STDMETHODCALLTYPE Hook_DrawAuto(ID3D11DeviceContext* c)
{
    g_otherDrawKindsSecond.fetch_add(1, std::memory_order_relaxed);
    g_realDrawAuto(c);
}
void STDMETHODCALLTYPE Hook_DrawIndexedInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o)
{
    g_otherDrawKindsSecond.fetch_add(1, std::memory_order_relaxed);
    g_realDrawIndexedInstancedIndirect(c, b, o);
}
void STDMETHODCALLTYPE Hook_DrawInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o)
{
    g_otherDrawKindsSecond.fetch_add(1, std::memory_order_relaxed);
    g_realDrawInstancedIndirect(c, b, o);
}
void STDMETHODCALLTYPE Hook_ExecuteCommandList(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore)
{
    g_commandListsSecond.fetch_add(1, std::memory_order_relaxed);
    g_realExecuteCommandList(c, list, restore);
}

void STDMETHODCALLTYPE Hook_PSSetShaderResources(ID3D11DeviceContext* c, UINT start, UINT n,
                                                 ID3D11ShaderResourceView* const* views)
{
    g_realPSSetShaderResources(c, start, n, views);
    if (reinterpret_cast<uintptr_t>(c) != Global<uintptr_t>(addr::g_D3DContext))
        return;
    if (start == 0 && n > 0)
        g_srv0 = views ? views[0] : nullptr; // for the one-eye draw log
    if (!g_trackerSrvCount)
        return;
    for (UINT i = 0; i < n; ++i)
    {
        const UINT slot = start + i;
        if (slot >= static_cast<UINT>(kTrackedSlots))
            break;
        if (views && IsTrackerSrv(views[i]))
            g_trackerBoundMask |= 1u << slot;
        else
            g_trackerBoundMask &= ~(1u << slot);
    }
}

void STDMETHODCALLTYPE Hook_CopyResource(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src)
{
    if (IsMainResource(dst) && stereo::StereoActive() && GetCurrentThreadId() == g_presentThread)
        NoteCopyIntoMain(false, src, 0, 0);
    g_realCopyResource(c, dst, src);
}
void STDMETHODCALLTYPE Hook_CopySubresourceRegion(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dstSub, UINT x,
                                                  UINT y, UINT z, ID3D11Resource* src, UINT srcSub, const D3D11_BOX* box)
{
    if (IsMainResource(dst) && stereo::StereoActive() && GetCurrentThreadId() == g_presentThread)
        NoteCopyIntoMain(true, src, x, y);
    g_realCopySubresourceRegion(c, dst, dstSub, x, y, z, src, srcSub, box);
}

void STDMETHODCALLTYPE Hook_RSSetScissorRects(ID3D11DeviceContext* c, UINT n, const D3D11_RECT* rects)
{
    g_hudScissorSqueezed = false;
    const float* panel = g_hudLatched ? stereo::HudPanel() : nullptr;
    if (panel && g_hudViewportSqueezed && n == 1 && rects)
    {
        g_hudOrigScissor = rects[0];
        D3D11_RECT r = rects[0];
        SqueezeRect(panel, r);
        g_hudScissorSqueezed = true;
        g_realRSSetScissorRects(c, 1, &r);
        return;
    }
    g_realRSSetScissorRects(c, n, rects);
}

void STDMETHODCALLTYPE Hook_RSSetViewports(ID3D11DeviceContext* c, UINT n, const D3D11_VIEWPORT* vps)
{
    ++g_frame.viewports;
    if (g_hudLatched && n == 1 && vps)
    {
        g_hudOrigViewport = vps[0];
        g_hudViewportSqueezed = true; // force ApplyHudViewport to bind one or the other
        ApplyHudViewport(c);
        return;
    }
    if (n > 0 && vps && g_seenCount < 32)
    {
        const D3D11_VIEWPORT& v = vps[0];
        bool known = false;
        for (int i = 0; i < g_seenCount && !known; ++i)
            known = g_seen[i].x == v.TopLeftX && g_seen[i].y == v.TopLeftY && g_seen[i].w == v.Width &&
                    g_seen[i].h == v.Height;
        if (!known)
        {
            g_seen[g_seenCount++] = {v.TopLeftX, v.TopLeftY, v.Width, v.Height};
            AVP_LOG(kLog, "new viewport #%d: x=%.0f y=%.0f w=%.0f h=%.0f (count %u, current view %d)", g_seenCount,
                    v.TopLeftX, v.TopLeftY, v.Width, v.Height, n, Global<int>(addr::g_CurViewIndex));
        }
    }
    g_realRSSetViewports(c, n, vps);
}

HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    g_presentThread = GetCurrentThreadId();
    static bool haveWindow = false;
    if (!haveWindow)
    {
        DXGI_SWAP_CHAIN_DESC desc{};
        if (SUCCEEDED(sc->GetDesc(&desc)) && desc.OutputWindow)
        {
            SetGameWindow(desc.OutputWindow);
            haveWindow = true;
        }
    }
    g_second.draws += g_frame.draws;
    for (int i = 0; i < 3; ++i)
        g_second.drawsView[i] += g_frame.drawsView[i];
    g_second.viewports += g_frame.viewports;
    g_frame = Counters{};
    ++g_framesThisSecond;
    EndGuiFrame();

    const int viewCount = Global<int>(addr::g_ViewCount);
    if (g_framesThisSecond > 1 && viewCount != g_viewCountSeen)
        g_viewCountChanged = true;
    g_viewCountSeen = viewCount;

    const DWORD now = GetTickCount();
    if (g_secondStart == 0)
        g_secondStart = now;
    if (now - g_secondStart >= 1000)
    {
        const float f = g_framesThisSecond ? static_cast<float>(g_framesThisSecond) : 1.0f;
        AVP_LOG(kLog,
                "views=%d%s fps=%u draws/frame=%.0f (view0 %.0f, view1 %.0f, other %.0f) viewports/frame=%.1f",
                g_viewCountSeen, g_viewCountChanged ? " (changed this second)" : "", g_framesThisSecond,
                g_second.draws / f, g_second.drawsView[0] / f, g_second.drawsView[1] / f, g_second.drawsView[2] / f,
                g_second.viewports / f);
        {
            char line[1536];
            int used = _snprintf_s(line, sizeof(line), _TRUNCATE,
                                   "  HUD: latched %u times, %u viewports squeezed, GUI draws/frame into the eye image "
                                   "%.1f / offscreen %.1f; debug-hidden %u; pass draws/frame (both eyes):",
                                   g_hudLatchesSecond, g_hudSqueezedViewportsSecond, g_hudDrawsMainSecond / f,
                                   g_hudDrawsOffscreenSecond / f, g_hiddenSecond);
            for (int j = 0; j < kHudPassCount; ++j)
                if (g_passDrawsSecond[j] && used > 0 && used < static_cast<int>(sizeof(line)))
                    used += _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE, " [%s] %.1f", kHudPasses[j].label,
                                        g_passDrawsSecond[j] / f);
            AVP_LOG(kLog, "%s", line);
        }
        g_hudLatchesSecond = g_hudSqueezedViewportsSecond = g_hudDrawsMainSecond = g_hudDrawsOffscreenSecond = 0;
        g_hiddenSecond = 0;
        if (g_unlistedSecond || g_otherThreadDrawsSecond || g_otherDrawKindsSecond || g_commandListsSecond)
        {
            char line[1024];
            int used = _snprintf_s(line, sizeof(line), _TRUNCATE,
                                   "  unlisted draws/frame %.1f (outside eye renders %.1f); per second: %u draws on other "
                                   "threads, %u indirect/auto draws, %u command lists; kinds (viewport, target, in eye "
                                   "render, sampled 1/4):",
                                   g_unlistedSecond / f, g_unlistedOutsideEyeSecond / f, g_otherThreadDrawsSecond.load(),
                                   g_otherDrawKindsSecond.load(), g_commandListsSecond.load());
            for (int i = 0; i < g_unlistedKindCount && used > 0 && used < static_cast<int>(sizeof(line)); ++i)
            {
                const UnlistedKind& k = g_unlistedKinds[i];
                used += _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE, " [%.0fx%.0f %s %s x%u]", k.w, k.h,
                                    k.mainTarget ? "eye image" : "offscreen", k.inEyeRender ? "in" : "out", k.count);
            }
            AVP_LOG(kLog, "%s", line);
            if (g_unlistedSecond)
            {
                LogHist("unlisted draw callers", g_unlistedCallers);
                LogHist("unlisted draws' main-loop frames", g_unlistedLoop);
            }
        }
        if (g_trackerHiddenSecond)
            AVP_LOG(kLog, "  TRACKER: duplicate motion tracker hidden, %.1f draws/frame (%d texture(s) known)",
                    g_trackerHiddenSecond / f, g_trackerSrvCount);
        g_trackerHiddenSecond = 0;
        if (g_copyKindCount)
        {
            char line[1024];
            int used = _snprintf_s(line, sizeof(line), _TRUNCATE, "  copies into the eye image:");
            for (int i = 0; i < g_copyKindCount && used > 0 && used < static_cast<int>(sizeof(line)); ++i)
            {
                const CopyKind& k = g_copyKinds[i];
                used += _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE, " [%s from %p %ux%u at %u,%u x%u]",
                                    k.region ? "region" : "whole", reinterpret_cast<void*>(k.src), k.srcW, k.srcH, k.x,
                                    k.y, k.count);
            }
            AVP_LOG(kLog, "%s", line);
        }
        g_copyKindCount = 0;
        g_unlistedSecond = g_unlistedOutsideEyeSecond = 0;
        g_unlistedKindCount = 0;
        g_otherThreadDrawsSecond = g_otherDrawKindsSecond = g_commandListsSecond = 0;
        for (uint32_t& n : g_passDrawsSecond)
            n = 0;
        LogHist("draw callers (first exe return address, sampled 1/32)", g_directCallers);
        LogHist("main-loop frames containing the draws", g_loopCallers);
        g_second = Counters{};
        g_framesThisSecond = 0;
        g_viewCountChanged = false;
        g_secondStart = now;
    }
    RenderTwiceOnPresent(sc); // old experiment (off); draws it issues are counted in the next frame
    unsigned syncInterval = sync;
    KeepGamePadEnabled();
    fp::OnPresent(reinterpret_cast<ID3D11DeviceContext*>(Global<uintptr_t>(addr::g_D3DContext)));
    stereo::OnPresent(sc, syncInterval); // VR: second eye render + submit, or the flat screen
    const HRESULT hr = g_realPresent(sc, syncInterval, flags);
    render_size::AfterPresent(sc); // between frames: the game's resize to SteamVR's size, if due
    return hr;
}

template <typename T>
bool HookVtableEntry(void* object, int index, void* detour, T* original, const char* name)
{
    void** vtable = *reinterpret_cast<void***>(object);
    void* target = vtable[index];
    MH_STATUS s = MH_CreateHook(target, detour, reinterpret_cast<void**>(original));
    if (s == MH_OK)
        s = MH_EnableHook(target);
    AVP_LOG(kLog, "hook %-22s at %p: %s", name, target, MH_StatusToString(s));
    return s == MH_OK;
}

void ProbeThread()
{
    // The device is created at startup; poll until the game has stored its context and swapchain.
    for (int i = 0; i < 600; ++i)
    {
        auto* ctx = reinterpret_cast<ID3D11DeviceContext*>(Global<uintptr_t>(addr::g_D3DContext));
        auto* swap = reinterpret_cast<IDXGISwapChain*>(Global<uintptr_t>(addr::g_SwapChain));
        if (ctx && swap)
        {
            AVP_LOG(kLog, "game context %p, swapchain %p -- installing hooks in d3d11/dxgi", ctx, swap);
            HookVtableEntry(ctx, kCtxDrawIndexed, reinterpret_cast<void*>(&Hook_DrawIndexed), &g_realDrawIndexed,
                            "DrawIndexed");
            HookVtableEntry(ctx, kCtxDraw, reinterpret_cast<void*>(&Hook_Draw), &g_realDraw, "Draw");
            HookVtableEntry(ctx, kCtxDrawIndexedInstanced, reinterpret_cast<void*>(&Hook_DrawIndexedInstanced),
                            &g_realDrawIndexedInstanced, "DrawIndexedInstanced");
            HookVtableEntry(ctx, kCtxDrawInstanced, reinterpret_cast<void*>(&Hook_DrawInstanced),
                            &g_realDrawInstanced, "DrawInstanced");
            HookVtableEntry(ctx, kCtxRSSetViewports, reinterpret_cast<void*>(&Hook_RSSetViewports),
                            &g_realRSSetViewports, "RSSetViewports");
            HookVtableEntry(ctx, kCtxRSSetScissorRects, reinterpret_cast<void*>(&Hook_RSSetScissorRects),
                            &g_realRSSetScissorRects, "RSSetScissorRects");
            fp::Install(ctx);
            HookVtableEntry(ctx, kCtxPSSetShaderResources, reinterpret_cast<void*>(&Hook_PSSetShaderResources),
                            &g_realPSSetShaderResources, "PSSetShaderResources");
            HookVtableEntry(ctx, kCtxCopyResource, reinterpret_cast<void*>(&Hook_CopyResource), &g_realCopyResource,
                            "CopyResource");
            HookVtableEntry(ctx, kCtxCopySubresourceRegion, reinterpret_cast<void*>(&Hook_CopySubresourceRegion),
                            &g_realCopySubresourceRegion, "CopySubresourceRegion");
            HookVtableEntry(ctx, kCtxDrawAuto, reinterpret_cast<void*>(&Hook_DrawAuto), &g_realDrawAuto, "DrawAuto");
            HookVtableEntry(ctx, kCtxDrawIndexedInstancedIndirect,
                            reinterpret_cast<void*>(&Hook_DrawIndexedInstancedIndirect),
                            &g_realDrawIndexedInstancedIndirect, "DrawIndexedInstancedIndirect");
            HookVtableEntry(ctx, kCtxDrawInstancedIndirect, reinterpret_cast<void*>(&Hook_DrawInstancedIndirect),
                            &g_realDrawInstancedIndirect, "DrawInstancedIndirect");
            HookVtableEntry(ctx, kCtxExecuteCommandList, reinterpret_cast<void*>(&Hook_ExecuteCommandList),
                            &g_realExecuteCommandList, "ExecuteCommandList");
            HookVtableEntry(ctx, kCtxOMSetRenderTargets, reinterpret_cast<void*>(&Hook_OMSetRenderTargets),
                            &g_realOMSetRenderTargets, "OMSetRenderTargets");
            HookVtableEntry(swap, kSwapPresent, reinterpret_cast<void*>(&Hook_Present), &g_realPresent, "Present");
            render_size::Install(swap);
            return;
        }
        Sleep(500);
    }
    AVP_LOG(kLog, "gave up waiting for the game's D3D11 context/swapchain");
}

} // namespace

void ResetHudViewport(ID3D11DeviceContext* ctx)
{
    if (g_hudLatched && g_hudViewportSqueezed && g_realRSSetViewports)
        g_realRSSetViewports(ctx, 1, &g_hudOrigViewport);
    if (g_hudScissorSqueezed && g_realRSSetScissorRects)
        g_realRSSetScissorRects(ctx, 1, &g_hudOrigScissor);
    g_hudViewportSqueezed = g_hudScissorSqueezed = false;
    g_hudLatched = false;
    g_curPass = -1; // the next eye render starts counting its passes afresh
}

void SetSecondRender(bool on)
{
    if (g_secondRender && !on)
        CompareEyes();
    g_secondRender = on;
}

void SetModDraws(bool on) { g_modDraws = on; }

void StartD3DProbe()
{
    std::thread(ProbeThread).detach();
}

} // namespace avp
