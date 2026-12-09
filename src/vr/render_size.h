#pragma once
// Resolution from SteamVR (setting ResolutionFromSteamVr, 2026-11-17, from the MOHW mod's render scale: "can we add the
// mohwvr steamvr resolution multiplier to avp"). The game has no render scale of its own: every target is the
// backbuffer's size. So while VR runs, the backbuffer is sized so that the part of it each eye shows (the Submit
// bounds of the symmetric frustum) has SteamVR's recommended eye size, its resolution setting included (the global
// slider and the per-app multiplier; no cap of the mod's own). The game resizes itself, through its own path
// (D3D_ResizeSwapChain, called between frames after Present), and ResizeBuffers (hooked in dxgi.dll) is given that
// size: the game then rebuilds its targets at it. Only with the game in windowed mode (in fullscreen its resize picks a
// display mode). The game's own size goes back when the setting is turned off or VR disconnects.

struct IDXGISwapChain;

namespace avp::render_size {

// Hooks IDXGISwapChain::ResizeBuffers (dxgi.dll, through the game's swap chain's vtable). Once.
void Install(IDXGISwapChain* swapChain);

// From the Present hook, after the real Present (main thread, between frames).
void AfterPresent(IDXGISwapChain* swapChain);

} // namespace avp::render_size
