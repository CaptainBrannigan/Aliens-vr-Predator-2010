#pragma once
// Player-facing settings: one table (settings.cpp) drives the values, the ini file and the SteamVR dashboard tab
// (vr/dashboard.cpp). Project rule: every adjustable setting is in the dashboard with a meaningful name; nothing is
// ini-only, and obsolete settings are removed rather than left in the file.
//
// File: avpvr_settings.ini next to the DLL, written whenever a value changes (created with the defaults if missing).
// Values are atomics: read from any thread.

namespace avp::settings {

// Reads the file (or writes the defaults). Call once at startup, before anything reads a value.
void Load();

// ---- Values ----
float IpdScale();      // eye separation, x the headset's IPD
bool GameCameraBase(); // eye cameras = the game's camera + the head's difference (keeps shake, recoil)
bool RollFromHeadOnly(); // the game camera's own roll is dropped, the head's roll stays (render only), all species
bool HeadPosition();        // the head's movement since the recenter moves the view (vr/stereo.cpp)
// Room-scale: once the head is RoomScaleStepDistance (metres) off the character across, the character steps under it
// (a left-stick input of RoomScaleStepSpeed and up), so the game's collision applies (vr/stereo.cpp).
bool RoomScaleStep();
float RoomScaleStepDistance();
float RoomScaleStepSpeed();
bool EyeFovBetweenFrames(); // view 0 between frames: the game camera's pose with the eyes' field of view (vs. its own)
bool ScreenWarp(); // screen warp effects (the Alien's fisheye) also in VR (hooks/screen_warp.h); off: skipped there
// The game's resolution follows SteamVR's recommended eye size, its resolution setting included, while VR runs
// (vr/render_size.h). One setting for all species. ResolutionFromSteamVr, default off (experimental).
bool ResolutionFromSteamVr();
// Its dashboard row's text (copied). Any thread.
void SetRenderSizeStatus(const char* text);
bool HudPanel();       // HUD squeezed into a panel (off = the game's full-view HUD, corners cut off)
float HudWidthDeg();   // panel width (16:9)
float HudDistance();   // metres: the eyes converge on the panel at this distance
float HudHeightDeg();  // panel centre above straight ahead
bool HideDuplicateTracker(); // marine: hide the flat-screen copy of the motion tracker left outside the panel
bool HideMarineReticle();    // marine: the HUD's crosshair and accuracy switches held off (hooks/d3d_probe.cpp)
// Head aim's look offset from the view (the playing class's), degrees.
void LookOffsetDeg(float* up, float* right);
bool HeadAim();              // the head drives the player's look / aim (vr/head_aim.h)
float TurnSpeedDeg();        // head aim's smooth turn, right stick fully deflected
float StickFullDeflection(); // VR stick deflection that counts as full (they rarely reach 1.0)
float TurnSpeed();           // right stick scale for the game's own look (head aim off)
bool Rumble();               // the game's rumble on the controllers' haptics (vr_input SetRumble)
float RumbleStrength();      // its scale, 0.1 .. 1

bool GunOnRightController(); // Marine: the first-person weapon model on the right controller (hooks/first_person.h)
// Its placement from the controller: off = right, up, forward (metres); angles = pitch (+ up), yaw (+ right), roll
// (degrees, the engine's conventions in the controller's frame).
void GunOffset(float off[3], float angles[3]);
bool ShotsFromGun(); // Marine: shots leave from the gun on the controller, along it (vr/shots.h)
bool LaserSight();   // a beam along the shots' line (vr/laser.h)
bool MuzzleFlashOnGun(); // Marine: the muzzle effects stay at the shots' origin on the gun (vr/shots.h)
// The flash from the shot origin, per weapon: off = right, up, forward in the gun's frame (metres; the settings are cm).
void MuzzleFlashOffset(float off[3]);
bool LeftHanded(); // the arms' animation mirrored, the gun on the left controller, triggers and grips swapped
// The Marine's flashlight (vr/shots.h): where it sits, and its offset there: right, up, forward (metres; the settings
// are cm). With the weapon, from the muzzle flash.
constexpr int kFlashlightGame = 0, kFlashlightHead = 1, kFlashlightChest = 2, kFlashlightRightHand = 3,
              kFlashlightLeftHand = 4, kFlashlightWeapon = 5;
int FlashlightMount();
void FlashlightOffset(float off[3]);
// A shoulder's move for the arm IK (hand 0 left, 1 right): off = outward, up, forward (metres; the settings are cm).
void ShoulderOffset(int hand, float off[3]);
// Holsters (vr/holsters.h). Zones in setting order; offsets = right, up, forward from the head (metres). Stomach and hip
// are mirrored pairs: their right is the distance to each side.
constexpr int kHolsterStomach = 0, kHolsterHip = 1, kHolsterChest = 2, kHolsterLeftShoulder = 3,
              kHolsterRightShoulder = 4, kHolsterZoneCount = 5;
bool Holsters();
bool HolsterGrabHand();   // the Marine's weapon goes to the hand that grabbed it
bool HolsterHoldToKeep(); // ... only while that grip is held
bool ShowGrabZones();     // draws every grab zone in the headset (vr/grab_view.h)
float HolsterRadius();
float HolsterDrop();      // metres, + lower
void HolsterOffset(int zone, float off[3]);
unsigned HolsterActionMask(int zone); // the XInput button the zone presses, 0 = none
// The shots' line on the gun: off = origin right, up, forward from the gun model's origin in its own frame (metres;
// the settings are cm); angles = pitch (+ up), yaw (+ right) from the barrel, degrees.
void ShotOffset(float off[3], float angles[2]);
// Per-weapon values: GunOffset and ShotOffset hold the current weapon's. The weapon changed (hooks/first_person.cpp,
// from the drawn gun's mesh): its profile replaces them -- its own, or the defaults the first time -- after the
// previous weapon's are kept; key = stable id (saved in the ini), name = for the dashboard. Any thread; cheap when
// the weapon is the same.
void SetCurrentWeapon(const char* key, const char* name);
// Per-species values the same way: every setting but the weapon ones and Debug (the Marine's and
// the Predator's bodies differ). key = the species' name (hooks/first_person.cpp, from g_PlayerSpecies).
void SetCurrentSpecies(const char* key, const char* name);
// Two-handed aim (hooks/first_person.cpp, from the MOHW mod): the left grip held with the left palm on the gun's
// barrel line points the gun at it. grabRadius / reach = how far from the line / along it the palm may be (metres);
// grip = the off hand's hold from the barrel line, right / up in the gun's frame (metres).
bool TwoHandedAim();
void TwoHandParams(float* grabRadius, float* reach, float grip[2]);
bool ArmsFollowControllers();  // Marine: each arm + hand follows its controller (hooks/first_person.h)
void BodyOffset(float* forward, float* up); // the first-person body model moved from the view, metres (render only)
float TorsoTurnDeg();   // the body's upper body turned from the stomach about the vertical, + right (render only)
float ElbowSwivelDeg(); // the arm IK's elbows turned about the shoulder-wrist line, + from out toward down
// The elbow model (hooks/first_person.cpp): the elbow's angle about the shoulder-wrist line, from the body's down,
// = follow x the wrist's roll, through a soft-knee curve per side (exact up to the knee, then easing toward the max);
// only the inward knee and max shrink (to inNearBody) as the hand comes in toward the body. Smoothed over smoothingMs.
struct ElbowModel
{
    bool enabled;
    float follow, inKneeDeg, inMaxDeg, inNearBody, outKneeDeg, outMaxDeg, smoothingMs;
};
ElbowModel ElbowModelSettings();
bool LayerAnimation();  // the hands (and the Marine's gun) also take the game animation's movement (first_person.cpp)
// hand 0 = left, 1 = right; as GunOffset (settings in cm). One setting for both hands, mirrored for the left (its
// right offset, yaw and roll reversed).
void HandOffset(int hand, float off[3], float angles[3]);
int HideBodyBonesFirst();     // bone hide on the first-person body: bones # first..last (1-based), 0 = off
int HideBodyBonesLast();
bool DebugMeshProbe(); // log the first-person body pass's draws (hooks/first_person.h)
bool DebugElbowLog();  // the elbow model logs both arms every frame (avpvr_fp.log)
int DebugHidePass();   // index into kHudPasses (hooks/hud_passes.h) whose draws are skipped, kHidePassUnlisted, -1 = none
int DebugHideDraw();   // only that pass's Nth draw (per eye render), 0 = all of them

// ---- Game controllers (hooks/xinput_hook.cpp) ----
// Each game controller product DirectInput lists to the game gets two dashboard rows (group "Game controllers"): its
// name with whether its input reaches the game (SetPadDeviceState), and "Hide from the game in VR", on by default and
// saved per product (id = VID + PID as hex: identical pads share the rows). Returns whether it's hidden. Game thread.
bool HidePadDevice(const char* id, const char* name);
enum PadDeviceState
{
    kPadNotConnected, // not in the game's last listing
    kPadSent,         // the device the game reads
    kPadNotRead,      // listed, but another device is the one read
    kPadHidden,
};
// id = nullptr: every product (before a listing: kPadNotConnected).
void SetPadDeviceState(const char* id, int state);
// True once after the player changed one of those rows (the game is then made to list its devices again).
bool TakePadDevicesChanged();
// The group's first row, the motion controllers: whether their input reaches the game (text = a string literal), and
// their name (SteamVR's model, copied; "Motion controllers" until known). Any thread; the name from one thread only.
void SetMotionControllersStatus(const char* text);
void SetMotionControllersName(const char* name);

// ---- Dashboard menu ----
struct MenuInfo
{
    const char* group;
    const char* label;
    bool isToggle;
    bool isChoice;   // value cycled with < >; text holds the current choice
    bool isInfo;     // read-only: text only
    bool hidden;     // not used by the class playing (or head aim is off): not shown
    float value;
    int decimals;
    const char* unit;
    const char* text;
};
int MenuCount();
bool GetMenu(int index, MenuInfo* out);
// Toggle (any steps), choice (+-1), number (steps x its step, clamped). Saves the file.
void AdjustMenu(int index, int steps);

} // namespace avp::settings
