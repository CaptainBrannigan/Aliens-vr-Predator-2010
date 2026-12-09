# AvP 2010 (AvP_DX11.exe) — first static pass, 2026-10-16

Program: `AvP_DX11.exe` (original, unpacked; identical code to the Scylla dump), image base `00400000`.
All addresses map 1:1 to x32dbg. Ghidra project: `C:\Dev\VR Mod\AVP2010\GhidraProjectFiles\AVP2010.gpr`.
No RTTI in the binary. Names below are mine, inferred from decompiles — confidence noted per item.

Raw outputs in this folder: `keyword_xrefs.txt`, `batch1..6.txt` (decompiles), `xrefs1..4.txt`.
Scripts in `..\GhidraScripts\`: `KeywordStringXrefs.java`, `DecompileList.java` (decompile + callers/callees),
`XrefsAndVtables.java` (`x:ADDR` xrefs, `v:ADDR:N` vtable dump).

---

## 1. Render camera — the main injection point (high confidence)

`PTR_DAT_009ccd48` → **current view's camera struct**. Read in 116 functions.
It points into an **array of view cameras** at `009DB198`, stride `0x15C`:

| Global | Meaning |
|---|---|
| `009CCD48` | pointer to current view camera (initial value `009DB198`) |
| `009CCD4C` | view count — **1** in the exe, never written by code |
| `009CCD50` | current view index |
| `009DB190` | current view bit mask (`1 << index`) |
| `009CCD58` | camera dirty flag (set by every setter) |

Camera struct layout (view 0 absolute address in parentheses):

| Offset | Field |
|---|---|
| `+0x00` (`009DB198`) | position vec3 |
| `+0x0C` (`009DB1A4`) | 3×3 rotation, 9 floats |
| `+0x30/+0x34/+0x38` (`009DB1C8/009DB1CC/009DB1D0`) | derived pitch / yaw / roll (asin/atan2 of the matrix) |
| `+0x50..+0x88` (`009DB1E8..009DB220`) | 5 frustum plane normals (built by recompute) |
| `+0x8C..+0xC4` | abs() of those normals (culling) |
| `+0xC8..+0xD8` (`009DB260..009DB270`) | frustum plane distances |
| `+0xDC` / `+0xE0` (`009DB274/009DB278`) | probably far / near clip (set via `FUN_004f9320` / `FUN_004f9340`) |
| `+0xE4` (`009DB27C`) | aspect (runtime dump: 1.7778) ; `+0xE8` = 1/aspect |
| `+0xEC` (`009DB284`) | **horizontal half-FOV, radians** (dump: 0.871) ; `+0xF0` 1/cos, `+0xF4` tan, `+0xF8` 1/tan |
| `+0xFC` (`009DB294`) | **vertical half-FOV, radians** (dump: 0.589 → 67.5° vertical) ; `+0x100` 1/cos, `+0x104` tan, `+0x108` 1/tan |

Setters (all write through `009CCD48`, set the dirty flag, most call recompute):

| Function | Role |
|---|---|
| `FUN_004fa050(float* pos3)` | set position (+ plane distances) |
| `FUN_004fa170(float* mat9)` | set rotation matrix, derive Euler, recompute |
| `FUN_004fa2a0(float* quat)` | set rotation from quaternion (FlyCam path) |
| `FUN_004fa3e0(hHalfFov, aspectScale)` | set horizontal FOV, derive vertical |
| `FUN_004fa560(vHalfFov, aspectScale)` | set vertical FOV, derive horizontal |
| `FUN_004f9590` | recompute frustum planes from rotation + FOVs |
| `FUN_004fa6e0` | camera defaults init |

Who drives the camera:

| Function | Role | Confidence |
|---|---|---|
| `FUN_00695760` | **gameplay camera apply** (camera component vtable `+0x08`): builds pos/rot/FOV and calls the setters above. Has FlyCam/FixCam branches | high |
| `FUN_00695d10` | camera component update (vtable `+0x0C`): spring/collision position smoothing. Gated by cvar `AVP.Camera.Update` (`009D2828`) | high |
| `FUN_006ff350` | entity tick that calls the two above every frame via component at `entity+0x28` (shared by 16 entity vtables) | high |
| `FUN_0052a160` | cinematic camera: pos `+0x38`, matrix `+0x44`, vFOV `+0x9C`; only when `DAT_009ea24d` | high |
| `FUN_0063e6b0` | camera shake, applied per view by modifying the rotation | high |
| `FUN_006f54d0` | copies pos+matrix from an object into the camera (caller `FUN_006ef6e0`) — unidentified | open |
| `FUN_00617f15` | saves camera → renders something with a temp camera → restores (render-to-texture? Predator mask / scope?) | medium |
| `FUN_005d8790` | viewport/letterbox/aspect setup from screen size (`DAT_009faafc` w, `DAT_009fab00` h); `FUN_004f9360` = viewport rect | medium |

Camera component class: vtable `0091D694` (ctor `FUN_00696d00`). Four more subclasses share
the apply/update slots: `00920054`, `00921360`, `009226E4`, `00923280` (probably per-species/vehicle).

`DAT_009ea24d` = **"cinematic playing" flag** (gates the cutscene camera and the player look/input code) — medium-high.
Confirmed 2026-10-18: set for the whole of in-engine cutscenes (e.g. the Alien's after an X press), during which the
camera component's apply is NOT called -- the cutscene camera writes view 0 itself (own FOV 75 x 46.7 deg, aspect 16:9).
The back buffer's alpha is 0 under the 3D scene and Bink videos (menus write 1): anything showing it needs alpha forced.
`"-letterbox"` (`FUN_0063c5f0`) is only the console's full-screen FMV command options, not cutscene state.

### Multi-view lead (unverified, potentially big)
The engine loops over views (`FUN_0063e6b0`, `FUN_00662780`, `FUN_0075cc60` allocates per-view arrays).
The runtime dump shows a second, identity-initialized camera struct at `009DB2F4` (= `009DB198 + 0x15C`).
Split-screen heritage, probably. **Live test:** set `009CCD4C` to 2 early (or patch the data section) and see whether
the game renders two viewports. If it does, that's a native two-eye render path, cheaper than alternating eyes.

---

## 2. Player look / aim (high confidence on roles, offsets need live check)

Look-controller base class: vtable `0091FAB8` (ctor `FUN_0069e570`, registers `Controls.*` sensitivity/aim-assist cvars).
Intermediate `00920D70` (ctor `006AB140`), then one class per species, made by `FUN_0081A800` (which recreates the
player's controller whenever the connected-pad count changes, stored at `playerEntity+0x30`): **Predator `00923C88`,
Alien `009220F8`, Marine `00922E40`** (live 2026-10-17; `g_PlayerSpecies` `009D4BA0` = 0 / 1 / 2). Every instance has
`ctrl+0x60` pointing at `ctrl+0x30` or `ctrl+0x48` (the shadow-vtable validator). `ctrl+0x04` (and a camera
component's `+0x04`) is the owner's entity id, not a pointer: ids count up from `00989680` (10,000,000) with each spawn,
odd values included (2026-12-09, a multiplayer log: checking it as an aligned pointer rejected ~3 respawns in 4).

**Live (2026-10-17, log-only shadow hook on `+0x9C`, `src/hooks/look_probe.cpp`) — corrections to the table below:**
- `SetLookDirection` runs ~115 times a second (every rendered frame), always from `UpdateLook` (`006ADE3A`).
- Its argument is a **world-space unit direction (x, y, z, 0)**, not a quaternion. **The engine's world y points
  DOWN** (y > 0 = looking down; matrix column 1 -- camera and body -- is the "down" axis, the projection's negative
  P11 flips it back for the screen; OpenVR -> engine is a 180-degree turn about x, hence head yaw -1 / pitch +1 /
  roll -1). Engine angles: + pitch = up, + yaw = right.
- `ctrl+0x20` = **pitch** input (actions 1 + 3, where invert-Y applies), `ctrl+0x24` = **yaw** input (actions 0 + 2).
- No stored yaw/pitch: each tick starts from the character's current look in the **body frame** — a 3x3 from the
  character's virtual base (`character + 4 + vbtable[2]`, vtable `+0x0C`, zero-argument thiscall; local = M^T world,
  M's columns = body axes) — adds the stick deltas, clamps, and transforms back. The same orientation is a quaternion
  at `[character+0x3C] + 0xA8`.
- Pitch limits relative to the body (UpdateLook clamps asin(-y_local) to [-(90° − `+0xD4`), 90° − `+0xD0`]):
  up 90° − `+0xD0`, down 90° − `+0xD4`: Marine 85 up / 75 down, Predator 85 up / 80 down.
  **Yaw relative to the body is capped at about ±90°; past it the body itself turns** (all species).
- Marine / Predator: body down axis = world down (0, 1, 0). **Alien: the body frame follows the surface** (walls:
  rotated; ceiling: down axis (0, −1, 0), i.e. feet towards the ceiling); the look stays constant in body-local terms
  while the body rotates onto a new surface.
- The Alien's tutorial "look around" objective reads the render camera (it passed with head pitch, not stick pitch,
  while the VR camera ignored the game's pitch); the Marine's reads the look.

**Head aim (2026-10-17, `src/vr/head_aim.cpp`):** `+0x9C` replaced in the three species' shadow vtables. The mod keeps
a player frame (up = the body's up, heading turned only by the right stick and carried across surface changes) and
hands the original setter forward(frame × head), clamped to the controller's pitch limits; the eye cameras use the same
matrix. Only the **local player's** controller is steered: `EntityRegistry_Find` (`004119D0`, thiscall on
`00A6DC80`, `(handle, 1)`, `RET 8`) with the handle at `[g_GameScene (00A71C50)] + 8` gives the player entity, its
controller at `+0x30`; other controllers (other players' characters in multiplayer) are left alone.

**Netcode (static, 2026-10-17): open.** Network strings cover only connection management (Asura NetLink status and
connect/disconnect, `Network.TimeoutMilliseconds`, a `NetSim` latency / packet-loss simulator with console commands)
-- nothing on what a client sends for its look. Head aim goes through the game's own setter (stored at `ctrl+0x70`,
pushed to the character via `+0xB4`), so state-based replication (the usual "client sends its view direction")
carries it; if the host re-simulated look from stick input instead, it would see the game's own stick look. Next:
the character's `+0xB0/+0xB4` (vtable logged in `avpvr_aim.log` at activation) and their readers, and a live
two-player check.

| Function | Role |
|---|---|
| `FUN_006acba0` | subclass per-tick update (vtable `+0x08`), calls base `FUN_0069f650` |
| `FUN_0069f650` | base per-tick: computes turn speeds/aim assist, then calls `+0x60` |
| **`FUN_006ace60`** | **look update** (vtable `+0x60`): reads look actions 0–3 (`yaw = act1 + act3`, `pitch = act0 + act2`), × profile sensitivity (`DAT_00a71e14+0xCC/+0xD0`), aim assist, pitch clamp (`ctrl+0xD0/+0xD4`), yaw wrap, builds look direction, calls `+0x9C` |
| **`FUN_006ac1e0`** | **SetLookDirection** (vtable `+0x9C`): stores the look quaternion at `ctrl+0x70..+0x7C`, pushes it to the character (`character vtable +0xB4`), raycasts an aim point from the eye (`character vtable +0xBC`) |

→ Equivalent of MOHW's AimingController. Head look = override the direction passed to `FUN_006ac1e0`
(or the yaw/pitch inside `FUN_006ace60`), with the same additive-yaw / absolute-pitch design as MOHW.
The `+0xBC` aim-point call is the likely spot for **motion-controller aim**.

`DAT_00a71e14` = player profile/settings object: `+0xB5` invert Y, `+0xBA/+0xBB` aim/look assist on, `+0xCC/+0xD0` sensitivities.

---

## 3. Input (high confidence)

| Function | Role |
|---|---|
| `FUN_0060ded0(this, idx)` | read action value: `return idx < this[1] ? this[4][idx] : 0` — a float array of action states |
| `FUN_0060df40(idx)` | consume/clear an action |
| `FUN_0069ebb0(actionIdx, ?, consume)` | look controller's action read (checks UI/cinematic blocks, then `FUN_0060ded0`). 130 callers |
| `FUN_006256a0` | 35 action reads — probably the action-map builder; worth decompiling first when doing controllers |
| `FUN_00644f70` | pad-name → type (DirectInput names, XInput = 5) |

Look action indices: 0/2 = pitch pair, 1/3 = yaw pair. FlyCam uses its own map (0–2 move, 3–5 rotate, 6–8 speed, 9 roll reset, 10 invert).
This action array is the natural place to inject VR controller input (like MOHW's virtual pad, but one layer up).

---

## 4. Useful console variables (cvar registration: `FUN_0058c960` bool, `FUN_0058c9e0` float; `FUN_0058b7e0` exists-check)

| Cvar | Address | Use |
|---|---|---|
| `AVP.FlyCam` | `00A66534` (bool) | free camera — handy for stereo/IPD testing |
| `AVP.FixCam` | `00A66535` (bool) | freeze camera |
| `AVP.FlyCam.UseFOV` / `AVP.FlyCam.FOV` | `00A66536` / `009CFD74` | FlyCam FOV override |
| `AVP.Camera.Update` | `009D2828` (bool) | gates the camera position update |
| `Visibility.FreezeCameraNode` | `009FF318` (bool) | freezes the visibility/portal camera — relevant if the 2nd eye gets culled wrongly |
| `Visibility.RenderEverything` | `009FF31B` (bool) | disables visibility culling — quick test for stereo culling bugs |

Console commands exist too (`Camera.Shake.Start/Stop`, registered via `FUN_0058c900`).

---

## Suggested live-debugging order

1. Breakpoint `FUN_004fa170` / `FUN_004fa050` in gameplay: confirm `FUN_00695760` is the per-frame caller, and see what else writes the camera (cutscenes, Alien wall-walk).
2. Watch `009DB198` (pos) / `009DB1A4` (rotation) / `009DB284` (hFOV) in gameplay and confirm the values move as expected.
3. Try the multi-view test (`009CCD4C = 2`).
4. Breakpoint `FUN_006ac1e0`, read the quaternion at `ctrl+0x70` (`[ecx+0x70]`) while looking around, and confirm it's the player.
5. Toggle `AVP.FlyCam` / `Visibility.RenderEverything` if the console is reachable.

Open: `FUN_006f54d0`'s source object, what `FUN_00617f15` renders.

---

# Second pass (same day)

All identified functions/globals are now **named in the Ghidra project** (`ApplySymbols.java` from `avp_symbols.csv`);
the readable index is `FUNCTIONS.md`. Below, names are the applied ones.

## 5. D3D11 device and present (high confidence)

- `D3D_CreateDeviceAndSwapChain` (`0066C060`) is the only `D3D11CreateDeviceAndSwapChain` call. From the push order:
  **`g_D3DDevice` = `00A2581C`, `g_D3DContext` = `00A25820`, `g_SwapChain` = `00A25824`**.
  Swapchain: `g_BackBufferWidth`×`g_BackBufferHeight` (`00A25814`/`00A25818`), R8G8B8A8_UNORM_SRGB, 2 buffers, 60 Hz.
  No DXGI factory import — everything comes from that one call.
- `D3D_PresentFrame` (`0066A840`): `context->CopyResource(g_BackBuffer 00A2582C, g_SceneTarget 00A25828)` then
  `swapchain->Present(g_VSync, 0)`. **The game renders into its own offscreen target and copies it to the backbuffer** —
  that copy is the natural per-eye capture point (hook `D3D_PresentFrame`, or the swapchain's Present).
- Chain: `Render_EndFrame` (`005D8C00`) → `Render_FinishAndPresent` (`0067BF00`) → `D3D_PresentFrame`.

## 6. Multi-view rendering — deeper (static: strong; live: untested)

The engine is multi-view aware past culling, into the render queue:
- `Mesh_SubmitForViews` (`004E8F50`) walks every view, checks the view's **active byte at `cam+0x114`** (view 0: `009DB2AC`),
  builds a view bitmask and queues the mesh.
- `RenderQueue_SubmitMeshPerView` (`005D90B0`) / `RenderQueue_SubmitPerView` (`005D8FD0`) emit **one draw packet per view bit**
  with a per-view distance sort key (`View_SelectAndSortKey`).
- Decals (`Decal_SubmitForViews`), shadow/reflection passes (`ShadowOrReflect_RenderPerView`) do the same.
- `g_RenderOnlyCurrentView` (`009D9008`) restricts loops to the current view.
- Per-view viewport: `Cam_SetViewportRect` writes 4 floats at `cam+0x3C` (view 0: `009DB1D4`).
- `g_ViewCount` (`009CCD4C`) = 1 is initialized data and never written.
- **The array has exactly 4 slots** (`009DB198`, `009DB2F4`, `009DB450`, `009DB5AC`): the next unrelated global
  (`g_FlyCamInvertPitch` `009DB708`) sits at `+0x570` = 4 × `0x15C`, and slots 1–2 are referenced in code.
  4-player split-screen capacity — setting the count to 2 stays in bounds.
- **Viewport rect layout confirmed** by `Gui_MapRectToViewViewport` (`005D3F80`): `cam+0x3C` scaleX, `+0x40` scaleY,
  `+0x44` offsetX, `+0x48` offsetY (normalized, default 1,1,0,0). Side-by-side = view 0 `(0.5,1,0,0)`, view 1 `(0.5,1,0.5,0)`.
  That function maps HUD/2D drawing into the current view's viewport, so the HUD is per-view aware as well.
- `Render_BeginFrame`'s half-width mode (`g_HalfWidthMode` `009EA257`) is dead (BSS, never written).

Not found statically: the GPU-side loop that sets each view's D3D viewport from `cam+0x3C` and executes its packets.
That's what the live test answers.

## 7. Input — XInput layer (high confidence)

- `XInput_PollPad` (`00645AA0`) is the **only `XInputGetState` caller**: normalized sticks → `pad+0x248..+0x254`,
  buttons → `pad+0x258`, triggers → `pad+0x260/+0x261`, then fans out to button bytes `pad+0x1EC..`.
  Hooking the `XInputGetState` IAT slot (`008BC444`) is the MOHW-style virtual-pad route.
- `XInput_SetRumble` (`00659FB0`) is the only `XInputSetState` caller (driven by camera shake) — haptics hook.
- DirectInput8 is also imported (`FUN_00644530`), for keyboard/mouse and DirectInput pads.
- **Which pad the game uses, and which buttons it binds (static, 2026-11-04).** `IDirectInput8A::EnumDevices`(game
  controllers) with `Input_EnumPadDevice` (`00645750`) as the callback fills `g_PadDeviceList` (`00A20BCC`): each
  device gets a 0x2C entry (+0x0C instance GUID, +0x1C type from `Input_ClassifyPadName`, +0x24 "is XInput" from a WMI
  "IG_" + VID/PID match on the product GUID, +0x28 XInput index), **inserted at the head**, so the last device listed
  is device 0. `Input_CheckPadDevices` (`0081A800`) re-lists everything when the XInputGetCapabilities count differs
  from `g_PadCapsCount` (`00A72104`), takes device 0 as the pad (`Input_SelectPadDevice` `006456E0`: XInput ->
  `XInput_EnablePad`, else the DirectInput device), rebinds the menus and recreates the player's controller. The
  bindings go **per listed device, by its type** (menus `00656EC0`, species controls `0081F1E0` / `00820980`): 3 =
  PS3, 4 / 5 = Xbox, else a generic layout that puts other actions on the same button codes (`0x628..`). **With no
  device listed, no pad button is bound at all**, even with the pad polled -- a PC without a real or virtual Xbox pad
  (a Pico player, 2026-11-04: every button reached the hook, nothing happened in the game). The mod
  (`hooks/xinput_hook.cpp`) hooks EnumDevices inside dinput8.dll: in VR it leaves out the devices hidden in its
  settings and lists a virtual "XInput XBOX 360 Pad" last, then marks that entry XInput pad 0, type 5.
  **Steam Input** lists up to 15 virtual pads ("Controller (XBOX 360 For Windows)", VID `28DE` PID `11FF`) even with no
  pad connected -- why the game bound the pad on most players' PCs (the author's included) and not on one with Steam
  Input off for the game. The mod's setting is per product, so they share one row.
- `Input_PackActionBits` packs actions 0..32 into a bitmask; action **names are not in the exe** (data-driven,
  probably in the `.asr` archives).

## 8. Dev console exists in the shipping build (high confidence on code, unknown how to open)

- `Console_Init` (`0058CA80`) creates it (`g_Console` `009E77A0`, vtable `008CBA10`), registers Clear/Help/etc.
- `Console_Tick` (`0058CE80`) opens it when `Console_IsAllowed` (`0079D4E0`): `009E1C58 != 0 && 009E15C8 == 0 && 009FFD38 == 0`.
  Neither of the first two is written directly — likely fields of an input/key-state struct.
- `Console_Show(show, instant)` = vtable `+0x14` (`0058D6B0`); a mod could just call it.
- If it opens, every cvar in §4 is live: FlyCam, `Visibility.RenderEverything`, etc.

## 9. First-person body/arms (lead only)

- `Char_SelectSkinAttachment` (`006A6450`): picks `FirstPerson.SkinAttachment` vs `ThirdPerson.SkinAttachment` by
  `character+0xE8` bit 2 → `character+0x98` is the skin object. Referenced from 6 character vtables (slots at `0091FF8C`, `009212CC`, `009240AC`, `0092424C`, `00924424`, `009245CC`).
- `Entity_CreateVisionAndWeaponComps` (`007062C0`): creates the VisionMode and Weapon components.
- The weapon/hands render path and whether the viewmodel uses its own FOV are still unknown — needs live work.

**Static pass (2026-10-17, start of the motion-controls work):**
- A character has **up to three skinned mesh parts** at `character+0x1C0..+0x1C8`, picked from a model-name list by
  mode: first person (`+0xE8` bit 2) list `00920034`, third person `00920028` (bit 3) or `0092001C`; each name is
  resolved by `FUN_004F2420`.
- They share **one skin object** at `character+0x98` (0x1A0 bytes, built from the model at `+0xB0` by `FUN_004D8430`);
  its `+0x3C` is compared against every part's `+0x04` -- most likely the shared **skeleton**. Parts are set per slot
  by `FUN_004D7F40(part, slot)`.
- `FUN_006F52C0(skin, character+0xAC)` binds the skin to the character's **animation/pose** (`+0xAC`); then the
  `FirstPerson.SkinAttachment` / `ThirdPerson.SkinAttachment` event goes out (`FUN_004F2F40`) -- presumably what the
  weapon attaches to (a bone of that skeleton), i.e. the weapon is its own model.
- **Skinning is on the GPU**: the skinned shaders take `g_axBoneMatrices` (a bone-matrix array in a constant buffer).
  Bone control can therefore sit at the CPU pose / matrix palette before upload (data writes, CEG-safe) or at the
  uploaded constant buffer per draw (the MOHW route).
- No bone names in the exe (data-driven, like the animation names). Dismemberment part names (`arm_left`,
  `Upper Right Arm`, ...) at `009D2240..`.
**Live (2026-10-17, user + `src/hooks/mesh_probe.cpp`):**
- The mesh-queue pass (`0053AB20`, return `00808E14`) draws the player's whole body and gun. All its skinned draws
  use one vertex shader and one bone buffer, **VS constant buffer slot 5, 6288 bytes, dynamic**.
- **The first-person body is one model** (one index / vertex buffer pair, 15 submeshes sharing one palette fill):
  user-found draw #7 = arms (1525 indices), #8 = hands (4461 indices). **The weapon is its own model** with its own
  palette fill (the pistol: draws #22-31, one index buffer). Draw numbers shift with state sorting; the buffers and
  index counts identify the parts.
- **Bone upload** (`FUN_00677E60`, the skinned-mesh draw): `Map(cb5, WRITE_DISCARD)` (returns to `00677F83`), then
  `FUN_00676D70` writes the header and `FUN_00675F30` the bones, `Unmap`, `VSSetConstantBuffers(5, 1, cb5)`, draws.
  Layout: `+0x00` the model's world matrix (4x4 row-major, translation in row 3), `+0x40` world * view * projection,
  `+0x80` float4 (near, 1/(far - near), 0, 0 on one path), **`+0x90` 128 bones**, each the source's row-major 4x4
  stored transposed as 3 float4 (columns 0-2 as rows, translation in w); (6288 - 144) / 48 = 128 exactly.
- Each bone's slot [row 2].z is overwritten with `1 - FUN_004D3390(bone)`: `FUN_004D3390` = thiscall(obj, i) returning
  `obj+0x15C[i]` (count `obj+0x160`) -- a **per-bone factor** in what is likely the skin object (0x1A0 bytes, so
  +0x15C fits), presumably the dismemberment hide; the shader rebuilds that rotation component.
- So there are two control points: per draw, rewrite the mapped bone buffer for the first-person body / weapon (render
  only: whole-model moves via the header's world and WVP matrices, per-bone moves via the bones); or the per-bone
  factor in heap memory (hide bones). The CPU source of the bone matrices is `FUN_00675F30`'s second argument.
- **Marine first-person bones** (user-found with the mod's bone hide, 1-based): left arm to the wrist 6-9, left hand
  10-25, right arm to the wrist 28-31, right hand 32-47. The weapon model follows the right controller when its
  world (and WVP = W' * W^-1 * WVP) is rewritten (verified 2026-10-17).
- **Marine bone map** (0-based, from the vertex read-back; model y is down, x- = left; parts 7 = arms, 8 = hands):
  5 head / neck (x0, highest), 6 left clavicle (torso parts only), 7 upper arm, 8 forearm, 9 hand, 10-24 fingers,
  25 forearm twist (parts 7 8), 26 upper arm twist, 27 left shoulder (torso parts 11 13 only); right 28-49 mirror
  it (28 clavicle ... 47 forearm twist, 48 upper arm twist, 49 shoulder). Torso / legs by centroid height (model y,
  feet ~0, head ~-1.65): 1 pelvis (-1.12), 2 stomach (-1.24), 3 spine (-1.33), 4 chest (-1.54), 50 top (-1.72),
  51 / 52 front pouches at belly height, 53-56 left leg (thigh, calf, foot, toe), 57-60 right leg, 61 belt front.
  The idle animation holds the left shoulder well forward; the mod's torso turn (from the stomach; a separate chest
  turn was tried and dropped as unneeded) turns bones 2-52 (not the hands) about the vertical before the arm IK, and
  an elbow swivel turns the IK's elbow about the shoulder-wrist line (+ from the arm's outward side toward down; the
  forearm-continuation hint alone leaves the elbows a little high and out). The twist bones sit
  outside the 1-based hide ranges above: an arm move that leaves them out stretches the wrist and upper arm.
- **Predator body** (bone map 2026-10-17; same mesh-queue pass; 17 parts, 17740 vertices, same vertex layout; the
  user's parts: biceps 7, forearms 13, hands 15, fingernails 16, the body drawn first so draw = part). 0-based:
  torso 1-4 (4 = chest, y -1.84: the Predator stands ~22 cm taller), 65 neck / head, 53 head back; left arm: clavicle
  6 (tiny), upper arm 7, forearm 8, hand 9, fingers 10-24 (5 x 3, tips 12 15 18 21 24 in part 16), gauntlet 25
  (heavy, parts 1-5 = its wrist computer, and 13) and 26, wrist blades 27, 29 (part 14); right: 30, 31, 32, 33, 34-48,
  gauntlet 49, blades 50, 52. Legs 54-61, front 62-64. In `kPredatorArms` (`first_person.cpp`): the gauntlet and
  blades ride the forearm with half the hand's roll.
- **Alien**: no rig yet; its first-person bodies (4- and 5-part models) flapped with a nearby 20-part human body (a
  kill), re-reading the bone map at each switch; an unrigged species' body now locks once mapped.
- **Marine body vertex** (stride 64, read back 2026-10-17): +0 position float3, +12 blend indices as 4 bytes (live:
  `57 1 0 0` with weights 0.94 / 0.06; +16 repeats the first bytes, purpose unknown), +20 blend weights as 4 x SHORT4N (`FF 7F 00 00 00 00 00 00` = 1, 0, 0, 0), +28 / +36 / +44 normal, tangent,
  binormal as half4, +52 two half2 UVs, +60 a float (1.0). Weight detection that only tried bytes missed it, so the
  first arm build never had hand centres.
- `src/hooks/first_person.cpp`: the bone buffer is re-uploaded before a first-person model's first draw (Map
  WRITE_DISCARD) with: bones collapsed (hide); each hand moved rigidly so its centre (the hand bones' bind-space
  centroids from a vertex read-back, under their current matrices) sits on its controller, turned by camera ->
  controller; then two-bone IK on the upper arm and forearm. Joints come from the same read-back: the centre of the
  vertices skinned across a joint's two segments (shoulder = torso / upper arm, elbow = upper arm / forearm, wrist =
  forearm / hand), taken through the game's current matrices each frame, so the segment lengths are the game's. The
  shoulder stays (follows the hand only past full reach), the elbow sits on the reach circle on the side where the
  forearm would continue straight back from the hand, the hinge frame (segment axis + bend normal) gives each
  segment's rotation, and the forearm twist bone takes half of the hand's roll about the forearm. Measured
  2026-10-17: the Marine's joints sit at shoulder / elbow / wrist x = 0.18 / 0.42 / 0.62 (bind), upper arm 0.26-0.28,
  forearm 0.23-0.24 (shoulder to wrist ~0.50, shorter than a player's reach). Stretching the segments (tried as an
  arm-length setting, removed) pulls the mesh out of line with the hands; the body offset (setting) instead moves the
  whole body model's world and WVP along its own level forward / up, bringing the shoulders under the head. **The
  body model's frame** (after the bones, before the world matrix): y = down, z = sideways (an offset along z moved
  the body sideways), x = forward or back (the mod settles the sign against the view direction). It **does not pitch
  with the view** (stayed level while the view went 0 to -60 deg); any look up / down posing would be in the bones
  (unchecked). The weapon's world
  matrix is carried from the camera's frame to the controller's. Bone layout per slot: the source's row-major 4x4 S
  stored as columns 0-2, S[2][2] rebuilt as (row0 x row1).z since its slot holds the per-bone factor.
- The character object the look controller passes to SetLookDirection is NOT the one holding the skin attachment
  fields (`+0x98` etc. read as floats there).

---

## 10. Steam CEG integrity checks (2026-10-16, live-confirmed)

The exe is not packed, but it carries **Steam CEG** tamper checks. With 54 inline (MinHook) hooks on game functions,
the game exits cleanly (exit code 0, no exception) about 0.6 s into the first level load, both times. The exit hook
(kernel32 `ExitProcess`, `avpvr_crash.log`) caught it: `ExitProcess(0)` from the `AVP_ConnectionState_Loading::PerformLoad`
thread, fake return address `0x8000DEAD`, stack wiped.

- Kill stubs: `FUN_0083A1C0`, `FUN_0083A2B0`, `FUN_0083A3A0`, plus unnamed ones at `0083A79F`..`0083AFEF` — each zeroes
  the stack, then jumps to `ExitProcess` through an obfuscated pointer (`DAT_0096E17C + DAT_0096E168`, ...).
- Callers (the checkers): `FUN_0083B0E0`, `FUN_0083B140` (and `FUN_0083A5C0`).
- A separate exit site at `00876FF0` (`call 00877CE0; push 0x8000DEAD; call [ExitProcess]`) uses 0x8000DEAD as the
  exit *code* — not the path seen live.

**Consequence:** no inline patches on CEG-checked game code. Use vtable-slot swaps (camera component, look controller,
entity tick are virtual), IAT hooks (XInput, kernel32), hooks inside system DLLs (swapchain Present in dxgi), direct
memory reads/writes of the camera structs, and hardware breakpoints for the few non-virtual functions.

**`.rdata` is checked too (live, 2026-10-16):** swapping only the five `CamComp_ApplyToRenderCamera` vtable slots in
`.rdata` (no code bytes changed, the hook never even ran) produced the same silent exit at the first level load.
So vtable-slot and exe-IAT hooks are out as well. **Virtual functions are hooked with per-object shadow vtables**
(`src/hooks/vmt_shadow.cpp`): a copy of the class vtable in mod memory with stub entries, and a heap scan that
validates each object (camera component: the constructor's fixed `.rdata` pointers `+0xA8 = 0091D4B4`,
`+0xE0 = 0091D4BC` and a settings pointer at `+0x7C`; the first try, an owner back-pointer, was wrong) before atomically repointing
its vtable pointer. Only heap memory is written.

---

## 11. Stereo: native multi-view ruled out, render-twice works (2026-10-16, live)

**Native multi-view is dead.** With `g_ViewCount = 2`, draw counts don't double. `RenderQueue_SubmitMeshPerView`
submits opaque meshes (alpha 1.0, most of the scene) as one state-sorted packet with all view bits, executed once;
only transparent objects and lights get per-view packets. So view 1 got only the light pass (35-70 draws), which
left view 0 unlit. Making opaque geometry per view would need code changes (CEG).

**Frame structure** (in-game state function at `00812330`): `Frame_BeginFrame(1)` (`00808DA0`),
`Frame_RenderScene()` (`0080A440` -> `Scene_RenderFrame(*0x00A71C50)` at `00808E00`), `Frame_EndFrame` -> present.
`Scene_RenderFrame` is ~30 subsystem passes; the mesh queue (`Scene_MeshQueuePass` `0053AB20`: open queue, traverse,
`RenderQueue_SortAndExecute`) is ~55% of the draws.

**Render-twice works:** from the swapchain Present hook, call `Frame_BeginFrame(1)` + `Frame_RenderScene()` again with
a moved camera. Two full renders per frame at 60 fps (4K, vsync); draws and viewport calls double. Requirements found:
- Only on gameplay frames (gate: the player camera component's shadow hook fired since the last Present). During the
  level load the second render hung the main loop.
- Skip the per-frame job batch join for the second render: `Scene_JoinJobBatchAndPost` (`004F9220`) ->
  `JobBatch_Join` (`004F6B90`) waits on one event per worker when `g_JobBatchKickFrame` (`009CCD0C`) ==
  `g_FrameCounter` (`009E1480`); the events were consumed by the first render -> infinite wait. Moving the kick frame
  aside for the second render (data write) fixes it.
- Camera motion blur must be off (it compares each render with the previous one -> the whole world smears).
- **Between frames, view 0 must hold the game's own camera** (2026-10-17): game logic reads it before the next camera
  apply. A wide head-centred camera left there (first builds) made the Predator's "look at" objectives never complete in
  VR; with the game's camera back (and head aim pointing it where the head looks) they do, with no pop-in.
- Culling is reused from the first render (per-frame visibility caches keyed by `g_FrameCounter`): no visible gaps
  even with a 30-degree yaw on the second render.
- **Leave the D3D lock after the second render (2026-10-17).** `Render_BeginFrame` -> `FUN_0066B070` enters the
  critical section `g_D3DLock` (`00A257FC`) that guards the device; only `D3D_PresentFrame` leaves it, after Present.
  The right eye's `Frame_BeginFrame` runs inside Present, so without one extra `LeaveCriticalSection` the main thread
  kept the lock with a recursion count = stereo frames rendered. Re-entrant, so the main thread never noticed, but
  the level loader (another thread, creating the next level's GPU resources) waited on it forever: every load after
  the first of a session sat on an animating loading screen. `avpvr_stereo.log` prints the recursion count (1 =
  balanced: the game's own, left after Present).
- **Resolution (2026-11-17, static):** every game target is the backbuffer's size; there's no render scale.
  `g_BackBufferWidth/Height` (`00A25814`/`00A25818`) start as `GetSystemMetrics` (or `00A208AC`/`00A208B0` when
  `00A208A1` is set, `FUN_00642680`), feed `D3D_CreateDeviceAndSwapChain`, and the resize `D3D_ResizeSwapChain`
  (`0066C340`, cdecl width, height, fullscreen) re-reads them after `ResizeBuffers` to rebuild the targets
  (`FUN_00669E10`, which also sets `g_ScreenWidth/Height`) and run the resize callbacks (`00A258BC`). Windowed, it keeps
  the swap chain's current size (GetDesc). `vr/render_size.cpp` uses this for "Resolution from SteamVR".
- Projection: `Cam_BuildProjection` (`004FA900`) takes the horizontal scale from the global `g_ProjectionAspect`
  (`009CCD54`), not `cam+0xE4`, so each eye writes its aspect there (and the game's value goes back on flat frames).
- **Blood in the left eye only (2026-11-04, a Virtual Desktop user's `avpvr_d3d.log`, Marine "Jungle" mission, the
  skinned body):** one draw the right eye's render never makes. It's in the late scene pass (`005FF120`), PS texture 0 =
  a 512x512 format-78 texture, and grows one quad (6 indices) at a time from 6 to 90 indices over ~5 s, as blood drops
  land. Other particle batches are drawn in both eyes (counts differ by a quad: each eye culls its own particles).
  Leads, not confirmed: the particle manager object at `009CF118` (draw `00606DA0`, called from `00606F60`, which is
  gated on `009EA243`; it iterates the emitters and calls each one's virtual draw). Its deferred list (entries at
  `009CF138`, count at `009CF238`, at most 64; appended by `00606620` from the entry drawer `00604CD0`, drawn and
  emptied by `006065A0`) is filled during each render, so it isn't the cause. The one-eye logger now records each
  draw's exe call chain, to name the emitter's draw on the next log. Chains seen in both eyes (2026-11-08, another VD
  user, Marine mission 1): the particle manager `006682B3 <- 00600872 <- 00604DD7 <- 006013FE <- 00606E51`, and the
  `005F88A0` list `006633D6 <- 005F8580 <- 005F83B7 <- 006635AA <- 005FF136`; that log missed the blood (kind table full
  of culling noise after 2.5 min; kinds are now keyed by caller instead of index count, and unseen ones dropped).
  **Acid (2026-11-09, K1T0's log, Marine mission 2, the Alien that drags you, dissolving):** left eye only, texture
  512x512 format 78, ~37 kinds and none right-only, drawn from `006682B3` (inside the particle draw `00666450`) `<-
  00600872` (`00600840`, the immediate draw: `View_ComputeVisibilityMask(1)` on the group's owner, then the material's
  +0x84 != -1) `<- 00604DD7` (`00604CD0`, the group draw) `<- 006013FE` (`006013C0`, the emitter's draw: vtable
  `008CFB6C` slot 1; slot 2 `00603B40` is its per-frame update, by `g_FrameDt`) `<- 00606E51` (`00606DA0`'s loop, the
  non-type-3 branch; type 3 objects remove themselves from the list when drawn). Other emitters take the same path in
  both eyes. `View_ComputeVisibilityMask` caches per object by `g_FrameCounter` (`obj+0x44`), which only advances in
  the timer update `FUN_00525FA0` (from `008090D0`), not between the renders, so its masks are shared; the frustum
  test `FUN_004E69D0` uses `g_CurViewCamera`, the zone test `FUN_0060C4E0` (skipped by `Visibility.RenderEverything`).
  No static gate explains a one-eye skip yet: `d3d_probe.cpp` now logs, for each particle group drawn in one eye only,
  its owner's and its own gates at that draw and after the right eye's render.

---

## 12. HUD: the GUI pass, the VR HUD panel, the motion tracker (2026-10-16/17, live)

**The HUD ignores the view's viewport rect** (`cam+0x3C`). Its only readers seen live: `Gui_MapRectToViewViewport`
for text drawn with flag 0x10, and `Render2D_FadeQuadInViewport` (`00656A80`, a colour quad -- the "flashing black
box" when the rect was squeezed).

**The HUD is the GUI pass**, `Gui_RenderPass` (`0079C480`, -> `Gui_RenderScreens` `00627EA0`), the last call of
`Scene_RenderFrame` (`00808F33`, returns to `00808F38`). It draws into the scene target with the engine's cached
full-screen viewport and sets no D3D viewport of its own -- so a squeeze can't hang off `RSSetViewports` inside it.

**Pass detection at draw time** (`src/hooks/d3d_probe.cpp`, table in `src/hooks/hud_passes.h`): `Frame_RenderScene`'s
return address `0080A44B` sits at a fixed stack slot A for each of the two renders (the game's, and the right eye's
from the Present hook, deeper). A is learned once per render by a stack scan (game render: the shallowest match,
since stale copies of the right eye's frame lie deeper; right eye: the deepest). After that, the running
`Scene_RenderFrame` call is read from A-4 (calls before `00808E93`'s `PUSH EDI`), A-8 (later argument-less calls),
A-12 (the GUI call: `PUSH 0` -> `[A-8] = 0`, `[A-12] = 00808F38`) or A-16 (`00808F0B` / `00808F14`, after
`PUSH ESI`): three to five dword reads per draw.

**VR HUD panel:** from the first GUI-pass draw to the eye's copy, the game's full-screen viewport (and scissors) are
squeezed into a 16:9 panel while the bound target is the scene target / back buffer; offscreen targets keep theirs.
Size, distance (per-eye convergence: centre tan = -eyeOffset / distance) and height are dashboard settings.

**Late passes in gameplay** (draw counts per pass, 2026-10-17): only `005FF120` (the whole 3D scene) and the GUI pass
draw; squeezing from `005FF120` shrank the world. Passes the user identified by hiding them: all lighting, prop
meshes, floor and wall meshes (among `0053AB20` / `005D7C50` / `005D2900` / ...; not yet tied to addresses).

**Marine motion tracker:** `Scene_RenderFrame`'s tail jump (`00808F4B`, when `009CFDED` != 0) -> `Hud_MarineTrackerTail`
(`006EF6A0`, only for `g_PlayerSpecies` (`009D4BA0`) == 2) -> `Hud_DrawMotionTracker` (`006C8810`) queues two quads
into the 2D batch, flushed by `Render2D_FlushBatch` (`00675560`) at the start of `Frame_EndFrame`: an 18-index draw
with a 512x512 texture (format 77: grid clock, wave, blips) and a 6-index draw with a 128x128 one (the objective
arrow). They run outside every listed pass. A **second, live copy** of the tracker -- no objective arrow, its clock
vanishing whenever the wave or a blip shows -- is some other draw sampling the 512x512 texture, placed for the flat
screen; it stays at its full-screen spot. Hiding every other draw that samples the HUD tracker's textures removes
exactly it (user-verified): `HideDuplicateTracker`, bound textures tracked in a `PSSetShaderResources` hook.
Not drawn by: other threads, command lists, indirect draws (all zero in gameplay).

**The reticle's draw number (live 2026-11-01):** it has no fixed draw. The GUI pass batches by texture (2D quads, one
VS / PS), 8-28 draws per frame, changing with what the HUD shows, and the reticle shares a 1024x1024 atlas batch: #9 of
108 indices with the pistol, #7 of 114 with the pulse rifle, while #9 with the rifle was another batch. The HUD reads
cvars: `AVP.HUD.ShowCrosshair` (`00A6694A`, written by `006AA920`) and `AVP.HUD.ShowWeaponAccuracy` (`00A6668D`, written
by `0069C0B0`), now forced off instead of hiding a draw. The older "GUI draw 1" hide was hiding whichever batch was
first. Camera shake: `CamShake_ApplyAllViews` (`0063E6B0`) runs in `Frame_Update` after the camera apply, so it only
reaches view 0; the right eye takes view 0's rotation at Present. It skips a shake when the filter at `009FFEF0` (a
data pointer, `bool __cdecl(shake, viewIndex)`, set by the game to `00809220` = fly camera on) returns true; with
"Keep the game camera's motion" off, the mod's filter skips them all (gun recoil is a shake: GameCameraBase alone
didn't take it out). **Rumble comes only from the shakes:** per shake, `CamShake_Falloff` (`0063E170`) and
`CamShake_Evaluate` (`0063E280`) give the view's turn and add to the two motors, which go to `XInput_SetRumble` (the
only `XInputSetState` caller; only for a pad flagged in `00A22BE8` = XInputGetCapabilities reports both motors,
`FUN_00659D60`). Rumble is zeroed unless `009CF488` is set, which `Frame_Update` refreshes every frame from
`0081C880(profile control options)`: option `+0x02` (vibration, presumably) and `+0x0A` (controller) on, `g_PadInUse`,
and `00A71E1E` / `00A71E22` not both set. The mod's filter evaluates each shake for view 0 itself on a scratch rotation
and sends the frame's total to the SteamVR haptics -- only while `009CF488` is set -- so rumble stays when the shake is
skipped; the virtual pad reports both motors.

**Pause / menus:** `Game_IsPausedWithMenu` (`0080A450`) is true for the in-game pause menu; VR shows those frames
(and cinematics) on the flat virtual screen, with the game's own aspect.

## 13. Weapons: firing and the shot's transform (2026-10-17, static)

**Character look / aim state** (Marine character vtable `009275E0`, same slots in 11 character classes): `+0xB0`
GetLookDirection / `+0xB4` SetLookDirection = `char+0x50..0x58`; `+0xB8` GetAimPoint / `+0xBC` SetAimPoint =
`char+0x5C..0x64` (when `[[char+0x24]+0x9C]` exists the four go through it instead: `006F1F50` / `006F1F90` /
`006F19A0` / `006F1A80`, likely the network-driven path). The look controller's SetLookDirection (`006AC1E0`) sets
both: the look, then the aim point = eye + look x the distance of a raycast from the eye (`0051B900`).
`00701240` blends the aim point toward scripted targets (four modes, `char+0x1E0..`) -- AI / scripted look-at.

**Ranged weapons:** base "Ranged Weapon" (ctor `007B3D40`, vtable `00935E90`, flags `+0x80` |= 0x80), one class per
type (factory `007BBB70`, type number at `+0x40`): 14 vtables (addresses.h `vt_RangedWeapons`).
- **Fire** (`+0xF4`, `007B1060`; `007B46A0` for `009360C0`): for each barrel (`+0x1C` array, count `+0x90 & 0xF`)
  with ammo, `007AF9E0(barrel)`, then `007A2DD0(1, 0)`.
- `007AF9E0`: `weapon->GetFireTransform(+0xE4)`, then `00641530(orientation, dir)` turns the direction into an
  orientation, and `[weapon+0xD0]->007B8A00(1, character, ?, pos, orientation, barrel)` -> `007B7CD0` spawns up to
  three visual effects (`00603A50(pos, orientation, ...)`; corrected 2026-10-31, these aren't the shot, see "Muzzle
  flash" below). **Only the returned position and direction reach the shot.**
- **GetFireTransform** (`+0xE4`): thiscall(weapon; character, muzzleHash, `*(ammo+0xA4)` (float), range (float),
  outPos[3], outDir[3], outMat[9], outDist, outTarget), RET 0x24 (call site `007AFAB5`). `007B3110` (12 classes):
  position + matrix from the character's attachment `muzzleHash` (`005DC920` on `char+4+vbase+0x68`, falling back to
  the character's position / body matrix); for the player (character flag `+0x160` bit 4 clear) direction = the
  character's **look** (`+0xB0`), or the muzzle axis when `weapon+0xCC` bit 2 is set; outDist = |aim point - muzzle|.
  AI characters aim at their target instead (`007A9B00` / `007A8F30`). `007B4CC0` (vtable `009361F0`): the same with
  a cached transform at `+0x118..`. `007AB1E0` (vtable `00935930`, type 6): direction = the muzzle matrix's column 2.
- Other `+0xE4` callers with the full argument list: `007B2460`, the main fire tick (slot +0x80): GetFireTransform,
  then per pellet the visual effects (`+0xC4`, `007B2DA0`; `007B5650` for vtable `009361F0`) and the shot itself
  (`+0xEC` `007B0D30`, or `+0xE8` `007B3540` for ammo type 4).

**Muzzle flash (static, 2026-10-31):** `007B8A00` (the "Shot_Spawn" of older notes) is the weapon's effect spawner:
thiscall(`weapon+0xD0`; kind, character, model, pos, orientation, barrel). Kind 0 = every shot (`+0xC4`), 1 =
`007AF9E0`, 2 = a one-shot behind `weapon+0xF9`; each has first / third person lists of up to 3 effect ids in
`[[weapon+0xD0]+4]`, per barrel (stride 0x118). The ids are data, so which one is the flash isn't known statically.
`007B7CD0` creates each with `00603A50` (flags 0xF, | 0x8000 for the local player), then a 0x6C attachment node (vtable
`008C3F50`, ctor `004DB7E0`) attached (`004DA390`) by socket hash (`+0xFC` first person, `+0x100` third) to the model
at `[char+0x24]+0x98`, or to a model hanging off it.

Node: +0x04 model, +0x08 next (head `model+0xD0`), +0x0C socket, +0x10 which skeleton (`model+0x3C`, 3 slots), +0x14 /
+0x20 local offset (flag 0x20), +0x34 position, +0x40 quaternion (x y z w, `0042B600`), +0x50 stamp (`model+0xC0`),
+0x58 flags (1 delete with the list, 2 owns the effect, **8 / 0x10 rotation / position not written by the game and
read as world**, 0x40 already world), +0x64 effect handle. Skeleton: +0x40 socket count, +0x44 sockets (stride 0x44:
position +0, quaternion +0x0C, parent bone +0x30, hash +0x34).

The effect follows when its model is submitted: `004D3960` (mesh submit, then each node) -> `004DC910` -> `004DC5A0`
(the node's world transform; recomputed from the CPU bones by `004D4AB0` -> `004DC6A0` -> `004DA8E0` when the stamp is
old) -> node slot +0x2C (`004DCC00`) -> effect slot +0x1C `SetTransform` (`00601AE0`: position +0x54, rotation +0x60).
So the flash spawned at the shot origin is snapped back to the game's own gun, which the mod only moves in the bone
buffer. `src/vr/shots.*` pins the muzzle socket's nodes instead (flags + position + quaternion, each frame).

**Left-handed mirror (static, 2026-10-31, untested live):** bind x = 0 is the body's middle (chest bone), left arm x-,
right x+, so `first_person.cpp` gives each arm bone B * partner * C, with B = x -> -x and C = S^-1 * B * S of the chest
bone (determinant +1, so no winding change, and it holds with the torso twisted). Pairs: Marine 6-27 / 28-49, Predator
6-24 / 30-48 plus the nearest reflected wrist bones; unmatched wrist bones ride their forearm. `avpvr_fp.log` gives the
worst bind mismatch ("left-handed:"), which tests the symmetry assumption. The per-bone factor stays with its slot.
Predator live 2026-11-01: fine, worst mismatch 0.027 m (the clavicle); arm joints mirror to within 1 cm. Marine live:
both wrists 90 degrees to the right. A hand keeps its angle to the game camera, so a reflection about a chest turned
by a from the view turns both hands by 2a the same way (the suspected cause: the Marine's stance); the arms from the
upper arm down now reflect about the view, keeping the shoulder. The log prints the chest's angle to check that.
User-confirmed: that fixed the wrists. The shoulders then sat wrong (right high, left low and forward): the Marine's
stance is also in its torso, so its whole upper body (bones 2-52) now reflects about the view through the stomach,
with the torso turn negated. The Predator keeps the chest + view split above.

**Shots from the gun (`src/vr/shots.*`):** `+0xE4` replaced in the 14 classes' shadow vtables; after the original,
for the local player's character (Marine, setting on) the line is put on the drawn gun: origin = the placed weapon
model's origin + the shot origin offsets (gun frame), direction = the game's through the placement + the shot angle
offsets (`fp::GunPlacement`). **Live 2026-10-17 (pistol = type 0, base class `00935E90`): shots follow the
controller** (walls). The game's own direction is the look to within 0.6 deg (camera frame (-0.01, -0.01, 1.00)); its
muzzle attachment sits near the hand (mapped through the placement it came out at the hand, not the barrel), hence
the origin offsets. A laser (`src/vr/laser.*`, SteamVR overlay as in the MOHW mod, fixed 30 m, no hit test) shows
the same line. **Multiplayer: shots from the gun work too** (user-verified 2026-10-17), so a client's shot line
reaches the game the same way. Tuned for the pistol: origin right -0.7, up 11, forward 12 cm; pitch +3.5, yaw -1.75
deg. Two-handed aim (MOHW port): the left grip held with the left palm within 15 cm of the barrel line (5-80 cm along
it) turns the gun frame (`PlacedGunWorld`) to aim at the palm, keeping the right hand's up. Open: the second fire
path, projectile weapons, the Smartgun's targeting.

**The Marine's flashlight (static, 2026-11-01):** "Torch", weapon type 14 (factory `0079E340`, ctor `007A73B0`, vtable
`00935500`). Update = slot +0x64 (`00935500+0x64 = 00935564`, `007A7CE0`): in state 6 it takes the character's look
(+0xB0) and `007A7370` -> `004DA5A0` writes it as the node's rotation (flag 8). `torch+0x9C` = a 0x20 record whose +4
is the light, an attachment node (vtable `008C40C8`, ctor `004DE290`, created by `007A7830`) on `[char+0x24]+0x98` at
socket hash `[009227DC]` (`06233516`). `AVP.MarinePlayer.TorchActive` isn't its state: `006CF870` sets it from the
cutscene flag. `src/vr/shots.*` pins the node like the muzzle effects.

**Raycast (static, unused yet):** `0051B900` = ray init, thiscall(ray; origin*, dir*, ignore entity handle, length
(float)), RET 0x10 (sets `[9]` ignore, `[10]` length, `[11]` 0, `[12]` 8, `[13]` -1); `0080CBD0(ray, 8, 00920EB8, 0,
0)` cdecl casts it and returns the static result `00A71D40` whose first float is the hit distance. SetLookDirection
uses it with the character's handle (`char + vbase + 8`) and range `[009AAA18]`.

**First-person weapon vs props:** the mesh-queue pass draws world props with the same skinned path, so "any
first-person model that isn't the body" also caught props passing within 1.5 m (a billboard, a light fixture snapped
to the hand, user-seen). The weapon is now a first-person model whose origin is within 0.35 m of the game's own hand
centre (the pistol: 0.09 m), and the body, once its bone map found both arms' joints, is kept while it's drawn.

**Which weapon (live 2026-10-17, pistol <-> pulse rifle):** the weapon's type number (`+0x40`) is **0 for both**
(plain Ranged Weapons, class `00935E90`: what tells weapons apart is their data, not the class); each weapon is its
own object (the player's two, owner entity the same, after a reload), so objects only identify a weapon within a
level. **The drawn gun mesh identifies it**: part count + its first two parts' index counts -- pistol `m10_2305_197`
(10 parts: 2305 197 271 171 1548 138 137 19 1438 381), pulse rifle `m8_2693_284` (8 parts: 2693 284 57 71 540 1649
115 6) plus a separate held 1-part model of 4 indices drawn twice (its ammo counter's two digits). The counter was
also taken for "the gun" on some frames (the shot origin moved by a few cm): the gun is now the held model with the
most parts. Per-weapon settings (gun offsets / angles, shot origin / angles) switch with the mesh id
(`settings::SetCurrentWeapon`, `Weapon.<id>.<setting>` in the ini).
