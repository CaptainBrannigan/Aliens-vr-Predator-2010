#include "render_size.h"

#include "openvr_session.h"
#include "../core/addresses.h"
#include "../core/log.h"
#include "../core/settings.h"

#include <MinHook.h>
#include <windows.h>
#include <dxgi.h>

#include <cmath>
#include <cstdint>
#include <cstdio>

namespace avp::render_size {
namespace {

constexpr const char* kLog = "avpvr_stereo.log";
constexpr int kSwapResizeBuffers = 13; // IDXGISwapChain vtable: Present 8, GetBuffer 9, ..., GetDesc 12, ResizeBuffers 13
constexpr uint32_t kMaxSize = 16384;   // D3D11's largest texture side
constexpr DWORD kRetryMs = 3000;
constexpr int kMaxTries = 3;

using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using GameResizeFn = void(__cdecl*)(int width, int height, int fullscreen);
ResizeBuffersFn g_realResizeBuffers = nullptr;

// Main thread (the game's resize runs from AfterPresent, and its own from its window code, same thread).
uint32_t g_forceW = 0, g_forceH = 0; // the size ResizeBuffers is given, 0 = the game's
bool g_applied = false;              // the backbuffer is at the SteamVR size
uint32_t g_gameW = 0, g_gameH = 0;   // the game's size before ours
uint32_t g_triedW = 0, g_triedH = 0; // the size the last tries were for
int g_tries = 0;
DWORD g_lastTry = 0;

bool Windowed(IDXGISwapChain* sc)
{
    BOOL fullscreen = FALSE;
    return SUCCEEDED(sc->GetFullscreenState(&fullscreen, nullptr)) && !fullscreen;
}

HRESULT STDMETHODCALLTYPE Hook_ResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT format,
                                             UINT flags)
{
    if (!g_forceW || !g_forceH || (w == g_forceW && h == g_forceH) || !Windowed(sc))
        return g_realResizeBuffers(sc, count, w, h, format, flags);
    // D3D_ResizeSwapChain stored w x h in g_BackBufferWidth/Height before this call and reads them again after it for
    // its targets, so they get the size too.
    HRESULT hr = g_realResizeBuffers(sc, count, g_forceW, g_forceH, format, flags);
    if (SUCCEEDED(hr))
    {
        AVP_LOG(kLog, "ResizeBuffers: %ux%u instead of the game's %ux%u", g_forceW, g_forceH, w, h);
        Global<int>(addr::g_BackBufferWidth) = static_cast<int>(g_forceW);
        Global<int>(addr::g_BackBufferHeight) = static_cast<int>(g_forceH);
        return hr;
    }
    AVP_LOG(kLog, "ResizeBuffers to %ux%u failed (0x%08lX): the game's %ux%u kept", g_forceW, g_forceH,
            static_cast<unsigned long>(hr), w, h);
    return g_realResizeBuffers(sc, count, w, h, format, flags);
}

// The backbuffer size whose eye parts (the Submit bounds: each eye's asymmetric frustum inside the symmetric one the
// game renders, vr/stereo.cpp BuildEye) are SteamVR's recommended eye size.
bool DesiredSize(uint32_t* w, uint32_t* h, uint32_t* recW, uint32_t* recH)
{
    if (!vr::RecommendedEyeSize(recW, recH))
        return false;
    float fracW = 0.0f, fracH = 0.0f;
    for (int e = 0; e < 2; ++e)
    {
        const vr::EyeGeometry& g = vr::Eye(e);
        const float tanH = std::fabs(g.tanLeft) > std::fabs(g.tanRight) ? std::fabs(g.tanLeft) : std::fabs(g.tanRight);
        const float tanV = std::fabs(g.tanTop) > std::fabs(g.tanBottom) ? std::fabs(g.tanTop) : std::fabs(g.tanBottom);
        if (tanH <= 0.0f || tanV <= 0.0f)
            return false;
        const float fw = (g.tanRight - g.tanLeft) / (2.0f * tanH);
        const float fh = std::fabs(g.tanBottom - g.tanTop) / (2.0f * tanV);
        fracW = fw > fracW ? fw : fracW;
        fracH = fh > fracH ? fh : fracH;
    }
    if (fracW < 0.1f || fracH < 0.1f)
        return false;
    const auto side = [](float v) {
        uint32_t s = static_cast<uint32_t>(std::ceil(v / 8.0f)) * 8; // multiples of 8
        return s < 256 ? 256u : s > kMaxSize ? kMaxSize : s;
    };
    *w = side(static_cast<float>(*recW) / fracW);
    *h = side(static_cast<float>(*recH) / fracH);
    return true;
}

// The game's own resize, to w x h (ResizeBuffers is given it). Main thread, between frames.
void Resize(uint32_t w, uint32_t h)
{
    g_forceW = w;
    g_forceH = h;
    reinterpret_cast<GameResizeFn>(addr::D3D_ResizeSwapChain)(0, 0, 0);
}

} // namespace

void Install(IDXGISwapChain* swapChain)
{
    if (g_realResizeBuffers || !swapChain)
        return;
    void* target = (*reinterpret_cast<void***>(swapChain))[kSwapResizeBuffers];
    MH_STATUS s = MH_CreateHook(target, reinterpret_cast<void*>(&Hook_ResizeBuffers),
                                reinterpret_cast<void**>(&g_realResizeBuffers));
    if (s == MH_OK)
        s = MH_EnableHook(target);
    AVP_LOG(kLog, "hook ResizeBuffers at %p: %s", target, MH_StatusToString(s));
    if (s != MH_OK)
        g_realResizeBuffers = nullptr;
}

void AfterPresent(IDXGISwapChain* swapChain)
{
    if (!g_realResizeBuffers || !swapChain)
        return;
    const uint32_t curW = static_cast<uint32_t>(Global<int>(addr::g_BackBufferWidth));
    const uint32_t curH = static_cast<uint32_t>(Global<int>(addr::g_BackBufferHeight));
    const bool on = settings::ResolutionFromSteamVr();
    const bool windowed = Windowed(swapChain) && Global<uint8_t>(addr::g_GameFullscreen) == 0;
    char status[128];
    uint32_t w = 0, h = 0, recW = 0, recH = 0;
    const bool want = on && vr::IsConnected() && windowed && DesiredSize(&w, &h, &recW, &recH);

    if (want)
    {
        if (curW == w && curH == h)
        {
            if (!g_applied)
                AVP_LOG(kLog, "game render size %ux%u: SteamVR's %ux%u per eye", w, h, recW, recH);
            g_applied = true;
            g_tries = 0;
            _snprintf_s(status, sizeof(status), _TRUNCATE, "%ux%u (SteamVR %ux%u per eye)", w, h, recW, recH);
        }
        else
        {
            if (w != g_triedW || h != g_triedH)
            {
                g_triedW = w;
                g_triedH = h;
                g_tries = 0;
            }
            const DWORD now = GetTickCount();
            if (g_tries < kMaxTries && (g_tries == 0 || now - g_lastTry >= kRetryMs))
            {
                if (!g_applied)
                {
                    g_gameW = curW;
                    g_gameH = curH;
                }
                ++g_tries;
                g_lastTry = now;
                AVP_LOG(kLog, "resizing the game %ux%u -> %ux%u: SteamVR's %ux%u per eye (try %d)", curW, curH, w, h,
                        recW, recH, g_tries);
                Resize(w, h);
                const uint32_t nowW = static_cast<uint32_t>(Global<int>(addr::g_BackBufferWidth));
                const uint32_t nowH = static_cast<uint32_t>(Global<int>(addr::g_BackBufferHeight));
                g_applied = nowW == w && nowH == h;
                if (!g_applied)
                    AVP_LOG(kLog, "the resize left %ux%u", nowW, nowH);
            }
            if (g_applied)
                _snprintf_s(status, sizeof(status), _TRUNCATE, "%ux%u (SteamVR %ux%u per eye)", w, h, recW, recH);
            else if (g_tries >= kMaxTries)
                _snprintf_s(status, sizeof(status), _TRUNCATE, "the resize to %ux%u didn't take (%ux%u)", w, h, curW,
                            curH);
            else
                _snprintf_s(status, sizeof(status), _TRUNCATE, "resizing to %ux%u", w, h);
        }
        settings::SetRenderSizeStatus(status);
        return;
    }

    // The game's own size: back to it if ours is in place.
    if (g_applied || g_forceW)
    {
        const uint32_t backW = g_gameW, backH = g_gameH;
        g_applied = false;
        g_tries = 0;
        g_triedW = g_triedH = 0;
        if (windowed && backW && backH && (curW != backW || curH != backH))
        {
            AVP_LOG(kLog, "resizing the game %ux%u -> %ux%u: its own size back", curW, curH, backW, backH);
            Resize(backW, backH);
        }
        g_forceW = g_forceH = 0;
    }
    if (!on)
        _snprintf_s(status, sizeof(status), _TRUNCATE, "off: the game's %ux%u", curW, curH);
    else if (!windowed)
        _snprintf_s(status, sizeof(status), _TRUNCATE, "needs the game's windowed mode (%ux%u)", curW, curH);
    else
        _snprintf_s(status, sizeof(status), _TRUNCATE, "waiting for SteamVR (%ux%u)", curW, curH);
    settings::SetRenderSizeStatus(status);
}

} // namespace avp::render_size
