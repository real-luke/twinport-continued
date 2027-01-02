#include "trainer.hpp"
#include "coop_camera_view.h"
#include "coop_menu.h"
#include "coop_rules.h"
#include "coop_input_bridge.h"
#include "coop_tracking.h"
#include "coop_wheel.h"
#include "twinport_i18n.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <process.h>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

extern "C" {
__declspec(dllimport) short __stdcall GetAsyncKeyState(int vKey);
__declspec(dllimport) void* __stdcall GetForegroundWindow();
__declspec(dllimport) unsigned long __stdcall GetWindowThreadProcessId(void* hWnd, unsigned long* processId);
__declspec(dllimport) unsigned long __stdcall GetCurrentProcessId();
__declspec(dllimport) void* __stdcall LoadLibraryA(const char* lpLibFileName);
__declspec(dllimport) void* __stdcall GetModuleHandleA(const char* name);
__declspec(dllimport) void* __stdcall GetProcAddress(void* hModule, const char* lpProcName);
__declspec(dllimport) int __stdcall SetEnvironmentVariableA(const char* name, const char* value);
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char* name, char* value, unsigned long size);
__declspec(dllimport) void* __stdcall CreateFileMappingW(void* file, void* attributes, unsigned long protect,
                                                    unsigned long sizeHigh, unsigned long sizeLow, const wchar_t* name);
__declspec(dllimport) void* __stdcall MapViewOfFile(void* mapping, unsigned long access, unsigned long offsetHigh,
                                               unsigned long offsetLow, std::size_t bytes);
__declspec(dllimport) int __stdcall CloseHandle(void* handle);
__declspec(dllimport) unsigned long long __stdcall GetTickCount64();
}

struct XInputGamepad {
    std::uint16_t wButtons;
    std::uint8_t  bLeftTrigger;
    std::uint8_t  bRightTrigger;
    std::int16_t  sThumbLX;
    std::int16_t  sThumbLY;
    std::int16_t  sThumbRX;
    std::int16_t  sThumbRY;
};

struct XInputState {
    std::uint32_t dwPacketNumber;
    XInputGamepad Gamepad;
};

using XInputGetStateFn = std::uint32_t(__stdcall*)(std::uint32_t dwUserIndex, XInputState* pState);

#pragma pack(push, 1)
struct JoyCapsA {
    std::uint16_t wMid;
    std::uint16_t wPid;
    char szPname[32];
    std::uint32_t wXmin, wXmax, wYmin, wYmax, wZmin, wZmax;
    std::uint32_t wNumButtons, wPeriodMin, wPeriodMax;
    std::uint32_t wRmin, wRmax, wUmin, wUmax, wVmin, wVmax;
    std::uint32_t wCaps, wMaxAxes, wNumAxes, wMaxButtons;
    char szRegKey[32];
    char szOEMVxD[260];
};
#pragma pack(pop)

struct JoyInfoEx {
    std::uint32_t dwSize;
    std::uint32_t dwFlags;
    std::uint32_t dwXpos;
    std::uint32_t dwYpos;
    std::uint32_t dwZpos;
    std::uint32_t dwRpos;
    std::uint32_t dwUpos;
    std::uint32_t dwVpos;
    std::uint32_t dwButtons;
    std::uint32_t dwButtonNumber;
    std::uint32_t dwPOV;
    std::uint32_t dwReserved1;
    std::uint32_t dwReserved2;
};

using JoyGetNumDevsFn  = std::uint32_t(__stdcall*)();
using JoyGetPosExFn    = std::uint32_t(__stdcall*)(std::uint32_t uJoyID, JoyInfoEx* pji);
using JoyGetDevCapsAFn = std::uint32_t(__stdcall*)(std::uintptr_t uJoyID, JoyCapsA* pjc, std::uint32_t cbjc);

constexpr std::uint32_t kJoyReturnAll        = 0xFF;
constexpr std::uint16_t kXInputDpadUp        = 0x0001;
constexpr std::uint16_t kXInputDpadDown      = 0x0002;
constexpr std::uint16_t kXInputDpadLeft      = 0x0004;
constexpr std::uint16_t kXInputDpadRight     = 0x0008;
constexpr std::uint16_t kXInputStart         = 0x0010;
constexpr std::uint16_t kXInputBack          = 0x0020;
constexpr std::uint16_t kXInputLeftThumb     = 0x0040;
constexpr std::uint16_t kXInputRightThumb    = 0x0080;
constexpr std::uint16_t kXInputLeftShoulder  = 0x0100;
constexpr std::uint16_t kXInputRightShoulder = 0x0200;
constexpr std::uint16_t kXInputA             = 0x1000;
constexpr std::uint16_t kXInputB             = 0x2000;
constexpr std::uint16_t kXInputX             = 0x4000;
constexpr std::uint16_t kXInputY             = 0x8000;
constexpr std::int16_t  kXInputLeftDeadzone  = 7849;
constexpr std::int16_t  kXInputRightDeadzone = 8689;
constexpr std::uint8_t  kXInputTriggerThresh = 30;
constexpr int           kMaxClones           = 3;
constexpr int           kMaxWinMmPads        = 4;
constexpr float         kPassengerEntryRadius = 7.5f;

constexpr int kVkLButton = 0x01;
constexpr int kVkRButton = 0x02;
constexpr int kVkTab     = 0x09;
constexpr int kVkSpace   = 0x20;
constexpr int kVkLShift  = 0xA0;
constexpr int kVkLAlt    = 0xA4;
constexpr int kVkW       = 'W';
constexpr int kVkA       = 'A';
constexpr int kVkS       = 'S';
constexpr int kVkD       = 'D';
constexpr int kVkF       = 'F';
constexpr int kVkC       = 'C';
constexpr int kVkG       = 'G';
constexpr int kVkCtrl    = 0x11;

constexpr float kPi    = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;

namespace A = shvi::nativedb::all;
using twinport_i18n::tr;
using twinport_i18n::trf;
using Vec3 = shvi::nativedb::Vec3;
using Ref = shvi_entity_ref;

namespace {

enum class MoveMode { Anim = 0, Direct = 1 };
enum class InputDevice : int {
    None = 0,
    Keyboard = 1,
    Pad1 = 2,   // XInput slot 1
    Pad2 = 3,   // XInput slot 2
    Pad3 = 4,   // XInput slot 3
    Joy0 = 5,   // WinMM connected pad #0 (e.g. PS4/PS5)
    Joy1 = 6,   // WinMM connected pad #1 (e.g. PS5/PS4)
    Joy2 = 7,   // WinMM connected pad #2
    Joy3 = 8,   // WinMM connected pad #3
    Pad0,       // Primary XInput pad, used by the single-controller demo
    Count
};

constexpr std::array kControllerSlots{InputDevice::Pad0, InputDevice::Pad1,
                                      InputDevice::Pad2, InputDevice::Pad3};

XInputGamepad host_gamepad(const coop_input::Snapshot::Pad& pad) {
    const auto buttons = pad.buttonsAndSticks;
    std::uint16_t mapped = 0;
    constexpr std::pair<std::uint16_t, std::uint16_t> kButtons[] = {
        {0x0001, kXInputStart}, {0x0002, kXInputBack},
        {0x0004, kXInputA}, {0x0008, kXInputB}, {0x0010, kXInputX}, {0x0020, kXInputY},
        {0x0040, kXInputDpadUp}, {0x0080, kXInputDpadDown},
        {0x0100, kXInputDpadLeft}, {0x0200, kXInputDpadRight},
        {0x0400, kXInputLeftShoulder}, {0x0800, kXInputRightShoulder},
        {0x1000, kXInputLeftThumb}, {0x2000, kXInputRightThumb}
    };
    for (const auto& [host, xinput] : kButtons) {
        if (buttons & host) mapped |= xinput;
    }
    return {mapped, static_cast<std::uint8_t>(buttons >> 16), static_cast<std::uint8_t>(buttons >> 24),
            static_cast<std::int16_t>(buttons >> 32), static_cast<std::int16_t>(buttons >> 48),
            static_cast<std::int16_t>(pad.look), static_cast<std::int16_t>(pad.look >> 16)};
}

struct WinMmPadInfo {
    bool connected = false;
    std::uint32_t joyId = 0;
    std::uint16_t vid = 0;
    std::uint16_t pid = 0;
    JoyInfoEx state{};
};

struct WinMmLoader {
    JoyGetNumDevsFn  getNumDevs = nullptr;
    JoyGetPosExFn    getPosEx = nullptr;
    JoyGetDevCapsAFn getDevCaps = nullptr;

    void init() {
        if (void* mod = LoadLibraryA("winmm.dll")) {
            getNumDevs = reinterpret_cast<JoyGetNumDevsFn>(GetProcAddress(mod, "joyGetNumDevs"));
            getPosEx   = reinterpret_cast<JoyGetPosExFn>(GetProcAddress(mod, "joyGetPosEx"));
            getDevCaps = reinterpret_cast<JoyGetDevCapsAFn>(GetProcAddress(mod, "joyGetDevCapsA"));
        }
    }

    int scan(WinMmPadInfo out[kMaxWinMmPads]) const {
        for (int i = 0; i < kMaxWinMmPads; ++i) out[i] = {};
        if (!getNumDevs || !getPosEx) return 0;
        std::uint32_t n = getNumDevs();
        if (n > 16) n = 16;
        int found = 0;
        for (std::uint32_t id = 0; id < n && found < kMaxWinMmPads; ++id) {
            JoyInfoEx ji{};
            ji.dwSize = sizeof(JoyInfoEx);
            ji.dwFlags = kJoyReturnAll;
            if (getPosEx(id, &ji) == 0) {
                WinMmPadInfo info{};
                info.connected = true;
                info.joyId = id;
                info.state = ji;
                if (getDevCaps) {
                    JoyCapsA caps{};
                    if (getDevCaps(id, &caps, sizeof(caps)) == 0) {
                        info.vid = caps.wMid;
                        info.pid = caps.wPid;
                    }
                }
                out[found++] = info;
            }
        }
        return found;
    }

    void poll_all(WinMmPadInfo pads[kMaxWinMmPads]) const {
        if (!getPosEx) return;
        for (int i = 0; i < kMaxWinMmPads; ++i) {
            if (!pads[i].connected) continue;
            JoyInfoEx ji{};
            ji.dwSize = sizeof(JoyInfoEx);
            ji.dwFlags = kJoyReturnAll;
            if (getPosEx(pads[i].joyId, &ji) == 0) {
                pads[i].state = ji;
            } else {
                pads[i].connected = false;
            }
        }
    }
};

const char* device_name(InputDevice dev, const WinMmPadInfo winmm[kMaxWinMmPads] = nullptr) {
    switch (dev) {
        case InputDevice::Keyboard: return "KB";
        case InputDevice::Pad0:     return "XPAD0";
        case InputDevice::Pad1:     return "XPAD1";
        case InputDevice::Pad2:     return "XPAD2";
        case InputDevice::Pad3:     return "XPAD3";
        case InputDevice::Joy0:
        case InputDevice::Joy1:
        case InputDevice::Joy2:
        case InputDevice::Joy3: {
            int j = static_cast<int>(dev) - static_cast<int>(InputDevice::Joy0);
            if (winmm && winmm[j].connected && winmm[j].vid == 0x054C) {
                if (winmm[j].pid == 0x0CE6 || winmm[j].pid == 0x0DF2) return "PS5";
                if (winmm[j].pid == 0x09CC || winmm[j].pid == 0x05C4) return "PS4";
            }
            static const char* kJoyNames[4] = {"JOY0", "JOY1", "JOY2", "JOY3"};
            return kJoyNames[j];
        }
        default: return "OFF";
    }
}

struct XInputLoader {
    XInputGetStateFn getState = nullptr;

    void init() {
        for (const char* dll : {"xinput1_4.dll", "xinput9_1_0.dll", "xinput1_3.dll"}) {
            if (void* mod = LoadLibraryA(dll)) {
                if (void* fn = GetProcAddress(mod, "XInputGetState")) {
                    getState = reinterpret_cast<XInputGetStateFn>(fn);
                    return;
                }
            }
        }
    }

    bool poll(std::uint32_t slot, XInputState& out) const {
        return getState && getState(slot, &out) == 0;
    }
};

struct CloneInput {
    float moveFwd = 0.0f;
    float moveRight = 0.0f;
    float aimRight = 0.0f;
    float aimUp = 0.0f;
    float throttle = 0.0f;
    float brake = 0.0f;
    float steer = 0.0f;
    bool walk = false;
    bool sprint = false;
    bool aim = false;
    bool fire = false;
    bool weaponCycleHeld = false;
    bool weaponCyclePressed = false;
    bool jumpPressed = false;
    bool vehTogglePressed = false;
    bool interactPressed = false;
    bool reloadPressed = false;
    bool accel = false;
    bool reverse = false;
    bool steerLeft = false;
    bool steerRight = false;
    bool handbrake = false;
    bool boost = false;
    bool driverAimHeld = false;
    bool driverFireHeld = false;
    bool driverBrakeHeld = false;
    bool lookBehindHeld = false;
    std::uint16_t pad = 0;  // the D-pad, as XInput has it
};

// 4PlayersCoop v2.1.0 (vyksav, 9a8fad9/07e2114), using TwinPort's routed input.
struct DriverCombat {
    bool aim, fire, cycle, handbrake;
};

DriverCombat read_driver_combat(const CloneInput& in, bool keyboard, bool enabled) {
    if (!enabled) return {false, false, false, in.handbrake};
    if (keyboard) return {in.aim, in.aim && in.fire, in.aim && in.weaponCyclePressed, in.handbrake};
    if (!in.driverAimHeld) return {false, false, false, in.handbrake};
    return {true, in.driverFireHeld, in.jumpPressed, in.driverBrakeHeld};
}

// The weapons of a player's bag by kind, one kind per slot of the wheel.
struct WeaponWheel {
    static constexpr std::uint64_t kHoldMs = 200;
    static constexpr std::uint64_t kMaxSampleGapMs = 300;
    InputDevice device = InputDevice::None;
    bool ready = false;
    bool open = false;
    std::uint64_t pressedAt = 0;
    std::uint64_t sampledAt = 0;
    int slot = -1;  // pointed at
    std::array<std::vector<std::uint32_t>, coop_wheel::kSlots> weapons;
    std::array<int, coop_wheel::kSlots> shown{};

    std::uint32_t selected() const {
        if (slot < 0 || weapons[slot].empty()) return 0;
        return weapons[slot][static_cast<std::size_t>(shown[slot])];
    }
};
constexpr std::uint32_t kFirstAidItem = 1;  // in the wheel's list, where the others are weapons

struct CloneSlot {
    Ref actor{};
    std::size_t slotId = 0;
    InputDevice device = InputDevice::None;
    bool usesNpcAppearance = false;
    Ref persChar{};
    // The game's own second protagonist, with their clothes and hair: given back where they stood, never deleted.
    bool borrowed = false;
    bool borrowedTaken = false;          // the story took them back: nothing to give back
    std::uint64_t lostSinceMs = 0;       // hidden or sent away by the story since then
    std::uint64_t regroupAtMs = 0;       // after a respawn: beside player 1 by then, or brought there
    bool borrowedVisible = true;
    Vec3 borrowedHome{};
    std::uint64_t independentModel = 0;
    std::string characterName = "Default";
    std::uint64_t storyCheckUntilMs = 0;  // a story character must stay visible until then, or P2 goes back to Jason
    std::uint32_t npcRelationship = 0;
    std::uint32_t npcDefaultRelationship = 0;
    bool npcBlockedEvents = false;
    bool wasMoving = false;
    bool wasInVeh = false;
    bool wasAiming = false;
    bool drewToAim = false;  // this press of the aim button has drawn a gun
    bool armed = false;
    float lastTaskHdgRad = -10.0f;
    float lastWalkPace = 0.0f;
    float smoothedWalkPace = 0.0f;
    coop_tracking::WalkWatch walkWatch;
    int lastDriveAction = -1;
    Ref lastDrivenVehicle{};
    bool driverAiming = false;
    std::optional<float> lastForwardSpeed;
    float currentSteerBias = 0.0f;
    Vec3 lastVehPos{};
    std::uint64_t lastVehPosMs = 0;
    std::uint64_t lastMovingSampleMs = 0;
    std::uint64_t deadSinceMs = 0;
    std::uint64_t reviveGraceUntilMs = 0;
    std::uint64_t reviveHelpSinceMs = 0;  // a teammate stands beside this downed player since then
    int revivePercent = 0;
    bool isDowned = false;
    std::uint64_t enteredVehAtMs = 0;
    std::uint64_t lastWalkTaskMs = 0;
    std::uint64_t lastVehActionMs = 0;
    std::uint64_t lastVehToggleMs = 0;
    std::uint64_t leavePendingUntilMs = 0;
    std::uint64_t lastJumpMs = 0;
    std::uint64_t lastBreakFreeMs = 0;
    std::uint64_t lastAiLockMs = 0;
    bool underCloseAttack = false;
    // Combat & weapon state
    WeaponWheel weaponWheel;
    int weaponIdx = -1; // -1 = unarmed
    std::uint32_t lastEquippedWeapon = 0;
    std::uint32_t pendingEquipWeapon = 0;
    std::uint64_t pendingEquipUntilMs = 0;
    std::uint64_t lastEquipTryMs = 0;
    std::vector<std::uint32_t> extraWeapons;
    std::uint32_t clipWeapon = 0;
    int clipAmmoLeft = 0;
    std::uint64_t lastAmmoEmptyTraceMs = 0;
    std::uint64_t reloadUntilMs = 0;
    std::uint64_t reloadStartMs = 0;  // 0: no reload under way
    int reloadStage = 0;              // 1 asked, 2 a task of its own: no other task until it ends, 3 seen running
    std::string notice;               // told to this player for a few seconds
    std::uint64_t noticeUntilMs = 0;
    int leavePercent = 0;             // START held to leave
    std::uint64_t lastCalmMs = 0;
    // The body answers to the player alone (guard_body): where it was, and what the game's scripts did to it.
    Vec3 guardAt{NAN, NAN, NAN};
    std::uint64_t guardMs = 0, guardFreeUntilMs = 0, guardWalkMs = 0, guardSinceMs = 0, lastInputMs = 0;
    Vec3 guardWalkAt{NAN, NAN, NAN};
    int guardFixes = 0;
    std::uint64_t meleeUntilMs = 0;      // a blow is being given
    std::uint32_t meleeBack = 0;         // the weapon to take again after it
    std::uint32_t holstered = 0;         // put away by a short press
    bool away = false;                   // the hands are to stay empty
    std::uint64_t awayMs = 0;
    std::uint64_t pinnedUntilMs = 0;     // held where they stand against the game's scripts
    float guardDirX = 0, guardDirY = 0;  // the way pushed, and since when
    std::uint64_t guardDirMs = 0;
    bool trunkOpen = false;              // choosing from a car's trunk
    Ref trunk{};
    std::uint32_t askedGun = 0;          // a found gun that would replace the real character's own: asked once
    std::uint64_t askedUntilMs = 0;
    std::uint16_t padBefore = 0;
    bool holdingHands = false;
    std::uint64_t handsAskedMs = 0;
    bool savedGuns = false;              // the real Jason or Lucia, spawned: their guns may be the saved game's
    bool jacking = false;                // getting in by pulling the driver out
    std::uint64_t climbCheckMs = 0;      // a jump that did not leave the ground is tried as a climb
    std::uint64_t lastShotMs = 0;
    std::uint64_t lastAimTaskMs = 0;
    std::uint64_t lastAimSwitchMs = 0;
    Vec3 lastAimGo{};
    Vec3 lastAimTarget{};
    bool lastAimWalking = false;
    Ref lastAimLock{};
    coop_aim::State aim{};        // where the right stick points
    coop_aim::State assistAim{};  // toward the assisted hostile
    float aimBlend = 0.0f;        // 0 = the stick's aim, 1 = on the hostile
    Vec3 aimHit{};                // where the shot goes: on the target when one is held, else along the aim
    Vec3 aimLine{};               // where the aim line meets the world: the reticle sits there
    Ref shotTarget{};             // the hostile the shot goes to (Auto lock or Assisted correction)
    bool shotBlocked = false;     // a teammate stands in that line of fire: the assist holds the shot
    std::uint64_t blockedSinceMs = 0;  // since when; Auto then looks for a target with a clear line
    Vec3 shotAt{};                 // where the last shot went (the head, over cover)
    bool flickArmed = true;       // Auto: the right stick is back near the centre, a flick may switch
    std::uint64_t lockCheckMs = 0;
    std::uint64_t lockSeenMs = 0; // Auto: last time the locked target was in sight
    bool lockChosen = false;      // Auto: the player picked this target (flick, LT taken back): cover does not drop it
    Ref droppedLock{};            // Auto: the target let go because it was out of sight, and when
    std::uint64_t droppedMs = 0;
    Ref keptLock{};               // Auto: the target held when LT was let go, taken back on a quick new LT
    std::uint64_t keptMs = 0;
    Ref passengerAimVehicle{};
    int passengerAimSeat = -2;
    const char* lockEvent = nullptr;  // why the lock changed this frame (acquire, flick, chain, hidden), for the log
    Ref targetVeh{};
    int targetSeat = -2;
    std::uint64_t targetVehUntilMs = 0;
    Ref assignedVeh{};
    int assignedSeat = -2;
    std::uint64_t assignedVehUntilMs = 0;
    std::uint64_t retryAssignedSeatAtMs = 0;
};

struct ProtagonistCombatState {
    Ref aimLock{};
    std::uint64_t lastShotMs = 0;
    std::uint64_t lastSwitchMs = 0;
    std::uint64_t lastAimTaskMs = 0;
    Vec3 lastAimGo{};
    Vec3 lastAimTarget{};
    bool lastAimWalking = false;
    bool wasAiming = false;
    bool prevSwitchLeft = false;
    bool prevSwitchRight = false;
    bool usingKeyboard = false;
    bool targetingModeSet = false;
};

std::atomic<bool> g_reqSpawn{false};
std::atomic<bool> g_reqBring{false};
std::atomic<bool> g_reqDelete{false};
std::atomic<bool> g_reqToggleCam{false};
std::atomic<bool> g_reqToggleMenu{false};
std::atomic<bool> g_menuAvailable{false};
std::atomic<bool> g_menuOpen{false};
shvi::ui::InputQueue g_menuInput(shvi::ui::KeyMap{{}});
std::atomic<bool> g_reqCycleDemo{false};
std::atomic<bool> g_reqCycleDev1{false};
std::atomic<bool> g_reqCycleDev2{false};
std::atomic<bool> g_reqCycleDev3{false};
std::atomic<bool> g_reqStealSkin1{false};
std::atomic<bool> g_reqStealSkin2{false};
std::atomic<bool> g_reqStealSkin3{false};
bool g_keyboardRegistered = false;

constexpr std::uint32_t kVkF8 = 0x77u;

struct CoopHotkey {
    std::uint32_t key;
    std::atomic<bool>& request;
    bool requireCtrl = true;
    std::atomic<bool> armed{false};
    bool held = false;
};
CoopHotkey g_hotkeys[]{
    {'0', g_reqCycleDemo, true},
    {'1', g_reqSpawn, true},
    {'2', g_reqBring, true},
    {'3', g_reqDelete, true},
    {'6', g_reqToggleCam, true},
    {kVkF8, g_reqToggleMenu, false},
    {'7', g_reqCycleDev1, true},
    {'8', g_reqCycleDev2, true},
    {'9', g_reqCycleDev3, true},
    {'Q', g_reqStealSkin1, true},
    {'E', g_reqStealSkin2, true},
    {'R', g_reqStealSkin3, true},
};

std::string g_statusPath;
bool g_overlayDisabled = false;
bool g_demoEnabled = false;
std::size_t g_demoTarget = 0; // Protagonist (0) or the selected clone.

template <typename Clones>
auto find_active_clone(Clones& clones, std::size_t slotId) {
    return std::find_if(clones.begin(), clones.end(), [slotId](const CloneSlot& clone) {
        return clone.slotId == slotId;
    });
}

struct ClonePreferences {
    InputDevice device = InputDevice::None;
    bool autoAssignDevice = true;
};

// Stable file values: -1 automatic, 0 unassigned, 1 keyboard, 2-5 controller.
int input_preference_value(InputDevice device, bool automatic) {
    if (automatic) return -1;
    if (device == InputDevice::Keyboard) return 1;
    const auto slot = std::find(kControllerSlots.begin(), kControllerSlots.end(), device);
    return slot == kControllerSlots.end() ? 0 : 2 + static_cast<int>(slot - kControllerSlots.begin());
}

InputDevice input_preference_device(int value) {
    if (value == 1) return InputDevice::Keyboard;
    return value >= 2 && value <= 5 ? kControllerSlots[value - 2] : InputDevice::None;
}

bool read_input_preferences(InputDevice& protagonist, std::array<ClonePreferences, kMaxClones>& clones) {
    std::ifstream file(coop_input::PreferencesPath());
    if (!file) file = std::ifstream(coop_input::LegacyPreferencesPath());  // assignment saved before 0.2.0
    std::string version;
    int main = -1;
    std::array<int, kMaxClones> devices{};
    if (!(file >> version >> main) || version != "coop-input-v1" || main < -1 || main > 5) return false;
    for (int& device : devices) {
        if (!(file >> device) || device < -1 || device > 5) return false;
    }
    protagonist = input_preference_device(main);
    bool used[static_cast<int>(InputDevice::Count)]{};
    used[static_cast<int>(protagonist)] = protagonist != InputDevice::None;
    for (std::size_t slot = 0; slot < clones.size(); ++slot) {
        const auto device = input_preference_device(devices[slot]);
        const auto id = static_cast<int>(device);
        if (device != InputDevice::None && used[id]) {  // one controller per player: the later one goes automatic
            clones[slot] = {};
            continue;
        }
        clones[slot] = {device, devices[slot] == -1};
        used[id] = device != InputDevice::None;
    }
    return true;
}

// The assignment the game really uses, for the launcher: pid, then players 1-4 (player n+2 is clone
// slot n), in the preference encoding (0 none, 1 keyboard, 2-5 controller slot 1-4). Players 3-4 were
// appended after 0.3.1: older launchers read the first two and ignore the rest.
std::string live_input_state(const std::array<InputDevice, kMaxClones + 1>& players) {
    std::string state = "coop-input-live-v1\n" + std::to_string(_getpid()) + "\n";
    for (const auto device : players) state += std::to_string(input_preference_value(device, false)) + "\n";
    return state;
}

bool save_input_preferences(InputDevice protagonist, const std::array<ClonePreferences, kMaxClones>& clones) {
    auto encode = [](InputDevice device, bool automatic) {
        return std::to_string(input_preference_value(device, automatic)) + "\n";
    };
    std::string contents = "coop-input-v1\n" + encode(protagonist, protagonist == InputDevice::None);
    for (const auto& clone : clones) contents += encode(clone.device, clone.autoAssignDevice);
    return coop_input::SavePreferences(coop_input::PreferencesPath(), contents);
}

std::size_t next_demo_target(std::size_t current, const std::vector<CloneSlot>& clones) {
    for (std::size_t slot = current; slot < kMaxClones; ++slot) {
        if (find_active_clone(clones, slot) != clones.end()) return slot + 1;
    }
    return 0;
}

InputDevice demo_device(std::size_t slotId, std::size_t target, InputDevice primaryPad,
                        const std::vector<CloneSlot>& clones) {
    if (slotId + 1 == target) return primaryPad;
    for (std::size_t slot = 0; slot < kMaxClones; ++slot) {
        if (slot + 1 != target && find_active_clone(clones, slot) != clones.end()) {
            return slot == slotId ? InputDevice::Keyboard : InputDevice::None;
        }
    }
    return InputDevice::None;
}

bool set_demo_target(std::size_t target) {
    if (target == g_demoTarget) return true;
    if (!SetEnvironmentVariableA("LARP_COOP_DEMO_REDIRECT", target ? "1" : "0")) {
        shvi::api()->log("story_probe: demo controller handoff failed");
        return false;
    }
    g_demoTarget = target;
    return true;
}

void init_paths() {
    const char* dir = std::getenv("VICTORY_SCRIPTHOOK_DIR");
    std::string base = (dir && dir[0]) ? (std::string(dir) + "\\shvi\\") : std::string("shvi\\");
    g_statusPath = base + "probe_status.txt";
    if (auto* marker = std::fopen((base + "overlay.off").c_str(), "rb")) {
        g_overlayDisabled = true;
        std::fclose(marker);
    }

}

void set_status(const char* text) {
    if (g_statusPath.empty()) return;
    std::FILE* f = std::fopen(g_statusPath.c_str(), "wb");
    if (!f) return;
    std::fputs(text, f);
    std::fclose(f);
}

std::string read_small_text(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return {};
    std::string text(64 * 1024, '\0');
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(file.gcount()));
    return text;
}

// <package>/language.txt ("auto" or a code, written by the launcher), else the language the game was started
// with, else the Windows locale, else English. Texts come from <package>/lang/<code>.ini; re-read when either
// file changes, so a choice made in the launcher or an edited translation shows without restarting.
std::uint64_t now_ms();

void refresh_language(const shvi_api* api) {
    static std::uint64_t nextCheckMs = 0;
    static std::string lastKey;
    const std::uint64_t now = now_ms();
    if (now < nextCheckMs) return;
    nextCheckMs = now + 2000;
    const auto root = coop_input::PackageRoot();
    std::string choice = root.empty() ? std::string{} : read_small_text(root / "language.txt");
    std::string game;
    if (const char* env = std::getenv("LARP_GAME_LANGUAGE")) game = env;
    const std::string system = coop_input::SystemLocale();
    const std::string code = twinport_i18n::resolve(choice, game, system);
    const auto file = root.empty() ? std::filesystem::path{} : root / "lang" / (code + ".ini");
    std::error_code error;
    const auto stamp = file.empty() ? std::filesystem::file_time_type{} : std::filesystem::last_write_time(file, error);
    const std::string key = code + "|" + std::to_string(stamp.time_since_epoch().count());
    if (key == lastKey) return;
    lastKey = key;
    auto& catalog = twinport_i18n::catalog();
    catalog.load(code, code == "en" || file.empty() ? std::string{} : read_small_text(file));
    char line[200];
    std::snprintf(line, sizeof(line), "story_probe: language %s (%zu texts; choice '%.16s', game '%.16s', system '%.16s')",
                  catalog.code().c_str(), catalog.size(), choice.c_str(), game.c_str(), system.c_str());
    api->log(line);
}

// Each text missing from the current language, once, so translators see what to add.
void log_missing_translations(const shvi_api* api) {
    for (const auto& key : twinport_i18n::catalog().take_missing()) {
        api->log(("story_probe: translation missing in " + twinport_i18n::catalog().code() + ": " + key).c_str());
    }
}

struct InputCadenceTrace {
    using Clock = std::chrono::steady_clock;

    void sample(const shvi_api* api, const coop_input::ReadStamp& stamp) {
        const auto now = Clock::now();
        if (ticks == 0) {
            start = previousTick = now;
        } else {
            const auto gap = std::chrono::duration_cast<std::chrono::microseconds>(now - previousTick).count();
            longestGapUs = std::max(longestGapUs, static_cast<unsigned long long>(gap));
        }
        previousTick = now;
        ++ticks;
        if (stamp.coherent) {
            ++coherent;
            if (previousSequence) {
                // Every publication advances the unsigned sequence by two, including when wrapping.
                const auto steps = static_cast<std::uint32_t>(stamp.sequence - *previousSequence) / 2;
                publications += steps;
                repeated += steps == 0;
            }
            previousSequence = stamp.sequence;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
        if (elapsed < 5000) return;
        char line[256];
        std::snprintf(line, sizeof(line),
                      "coop input cadence: window_ms=%lld ticks=%u coherent_reads=%u repeated_reads=%u "
                      "host_publications=%llu max_tick_gap_us=%llu",
                      static_cast<long long>(elapsed), ticks, coherent, repeated, publications, longestGapUs);
        api->log(line);
        *this = {};
    }

    Clock::time_point start{}, previousTick{};
    std::optional<std::uint32_t> previousSequence;
    unsigned ticks = 0, coherent = 0, repeated = 0;
    unsigned long long publications = 0, longestGapUs = 0;
};

std::uint64_t now_ms() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

bool valid(Ref ref) { return ref.lo || ref.hi; }
bool same(Ref a, Ref b) { return a.lo == b.lo && a.hi == b.hi; }
bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
bool key_down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

float dist_sq(Vec3 a, Vec3 b) {
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return dx * dx + dy * dy + dz * dz;
}

float wrap_rad(float r) {
    r = std::fmod(r, kTwoPi);
    if (r < 0.0f) r += kTwoPi;
    return r;
}

float angle_diff_rad(float a, float b) {
    float d = std::fmod(a - b + kPi * 3.0f, kTwoPi) - kPi;
    return std::fabs(d);
}

Vec3 lerp_vec3(Vec3 a, Vec3 b, float t) {
    return Vec3{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}

void log_pos(const char* label, Vec3 v) {
    char line[160];
    std::snprintf(line, sizeof(line), "story_probe: %s %.3f %.3f %.3f", label, v.x, v.y, v.z);
    shvi::api()->log(line);
}

bool accepts_hotkey(std::uint32_t key) {
    return key == '6' || key == kVkF8 || !g_menuAvailable.load();
}

void on_key(std::uint32_t vk, int isDown, void*) {
    if (g_menuOpen.load()) {
        shvi::ui::InputQueue::OnKey(vk, isDown, &g_menuInput);
    }
    for (auto& hotkey : g_hotkeys) {
        if (vk != hotkey.key || !accepts_hotkey(vk)) continue;
        if (isDown) hotkey.armed.store(!hotkey.requireCtrl || key_down(kVkCtrl));
        else if (hotkey.armed.exchange(false)) hotkey.request.store(true);
        break;
    }
}

void poll_hotkeys() {
    const bool ctrl = key_down(kVkCtrl);
    for (auto& hotkey : g_hotkeys) {
        if (!accepts_hotkey(hotkey.key)) continue;
        const bool held = (!hotkey.requireCtrl || ctrl) && key_down(static_cast<int>(hotkey.key));
        if (held && !hotkey.held) hotkey.request.store(true);
        hotkey.held = held;
    }
}

struct KeyEdge {
    int vk;
    bool wasDown = false;
    bool pressed() {
        bool down = key_down(vk);
        bool edge = down && !wasDown;
        wasDown = down;
        return edge;
    }
};

Vec3 spot_in_front(Ref player, bool hasForward, float dist) {
    Vec3 pos = A::GET_ENTITY_COORDS(player, true);
    if (!finite(pos)) return pos;
    if (hasForward) {
        Vec3 fwd = A::GET_ENTITY_FORWARD_VECTOR(player);
        float len = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y);
        if (finite(fwd) && len > 0.001f) {
            pos.x += (fwd.x / len) * dist;
            pos.y += (fwd.y / len) * dist;
            return pos;
        }
    }
    pos.x += dist;
    return pos;
}

bool build_cam_basis_3d(Vec3 camPos, Vec3 lookTarget, Vec3& outFwd, Vec3& outRight, Vec3& outUp);
constexpr auto kPublishCoopView = shvi::sdk::EngineHash("VI_COOP_SCENE_CAMERA");

// The line test of a camera against walls, asked on one tick and read on a later one: the game does it in its own
// physics step. The immediate test (START_EXPENSIVE_SYNCHRONOUS_...) reads a null pointer inside the engine once in
// a long while and freezes the game; a camera asks at every tick, aiming far less often.
// A line test that faults inside the engine can leave it locked: the game then freezes for good, a few faults later
// (seen on VODKA 0.9.2, five in a row as player 2 joined). After the first one no line is tested again in this run:
// the cameras stop at no wall, and shots go where they are aimed.
bool g_lineTestsOff = false;
bool line_test_ok() {
    const auto* api = shvi::api();
    if (!SHVI_API_HAS(api, native_call_succeeded) || !api->native_call_succeeded || api->native_call_succeeded()) return true;
    if (!g_lineTestsOff) api->log("story_probe: a line test faulted inside the game, none is made any more in this run");
    g_lineTestsOff = true;
    return false;
}

struct LineTest {
    std::int32_t handle = 0;
    void ask(Vec3 from, Vec3 to, Ref ignore, int options) {
        if (handle || g_lineTestsOff || !finite(from) || !finite(to) || !valid(ignore) || !A::DOES_ENTITY_EXIST(ignore)) return;
        handle = A::START_SHAPE_TEST_LOS_PROBE(from, to, -1, ignore, options);
        if (!line_test_ok()) handle = 0;
    }
    // True when the answer is there; `wall` tells whether something other than a person is in the way, `at` where.
    bool read(bool& wall, Vec3& at) {
        if (g_lineTestsOff) {
            handle = 0;
            wall = false;
            return true;
        }
        if (!handle) return false;
        // 16-byte cells as Kerosene reads them (status 1 = not yet, 2 = done; hit flag in the low byte)
        alignas(16) std::uint64_t hit[2] = {}, end[2] = {}, normal[2] = {}, entity[2] = {};
        const auto status = A::GET_SHAPE_TEST_RESULT(handle, shvi_p2u(hit), shvi_p2u(end), shvi_p2u(normal), shvi_p2u(entity), false);
        if (status == 1) return false;
        handle = 0;
        if (status != 2) return false;
        Ref what{};
        std::memcpy(&what, entity, sizeof(what));
        std::memcpy(&at, end, 3 * sizeof(float));
        wall = (hit[0] & 0xFF) && finite(at) && !(valid(what) && A::IS_ENTITY_A_PED(what));
        return true;
    }
};

// Shared camera for the story player and the clone.
// Driver orbit adapted from 4PlayersCoop v2.1.0 (vyksav, 9a8fad9/07e2114).
// Its offset belongs to one shared-camera driver/vehicle pair.
struct DriverOrbit {
    Ref driver{}, vehicle{};
    float yaw = 0.0f, pitch = 0.0f;

    Vec3 update(Ref nextDriver, Ref nextVehicle, float heading, float x, float y, bool behind, float dt) {
        if (!same(driver, nextDriver) || !same(vehicle, nextVehicle)) {
            driver = nextDriver;
            vehicle = nextVehicle;
            yaw = pitch = 0.0f;
        }
        yaw = wrap_rad(yaw - x * 2.6f * dt);
        pitch = clampf(pitch - y * 1.6f * dt, -0.30f, 0.55f);
        return {-0.20f - pitch, 0.0f, wrap_rad(heading + yaw + (behind ? kPi : 0.0f))};
    }
};

struct CoopCamera {
    bool supported = false;
    bool active = false;
    bool hasPose = false;
    float yawRad = 0.0f;
    float fov = 56.0f;
    float currentRadius = 6.3f;
    float currentPitch = 0.40f;
    float userPitchOffset = 0.0f;
    Vec3 camPos{0, 0, 0};
    Vec3 lookAt{0, 0, 0};
    Vec3 groupCenter{0, 0, 0};
    float groupSpread = 0.0f;
    float timeWithoutViewport = 0.0f;
    bool renderConfirmed = false;
    CoopCameraView renderedView{};
    enum Style { Classic, Smart, Aerial };
    int style = Classic;
    bool canProbe = false;   // set by the caller: the shape-test natives exist
    Ref probeIgnore{};
    float obstacleRadius = 1e9f;
    float probeTimer = 0.0f;
    LineTest wallTest;


    void enable(const std::vector<Vec3>& positions, Vec3 gameplayCamPos, float gameplayFov,
                bool hasGameplayRot, Vec3 gameplayRotRad) {
        update_group(positions);
        if (hasGameplayRot && finite(gameplayRotRad)) {
            yawRad = wrap_rad(gameplayRotRad.z);
            userPitchOffset = clampf(-gameplayRotRad.x - 0.20f, -0.30f, 0.55f);
        } else {
            float dx = groupCenter.x - gameplayCamPos.x;
            float dy = groupCenter.y - gameplayCamPos.y;
            yawRad = dx * dx + dy * dy > 0.01f ? wrap_rad(std::atan2(-dx, dy)) : 0.0f;
            userPitchOffset = 0.0f;
        }
        lookAt = Vec3{groupCenter.x, groupCenter.y, groupCenter.z + 0.65f};
        float dx0 = lookAt.x - gameplayCamPos.x;
        float dy0 = lookAt.y - gameplayCamPos.y;
        float horiz0 = clampf(std::hypot(dx0, dy0), 4.5f, 34.0f);
        float vert0 = clampf(gameplayCamPos.z - lookAt.z, 1.5f, 19.5f);
        currentRadius = std::hypot(horiz0, vert0);
        currentPitch = clampf(std::atan2(vert0, horiz0), 0.10f, 1.15f);
        float fx = -std::sin(yawRad);
        float fy =  std::cos(yawRad);
        float horiz = currentRadius * std::cos(currentPitch);
        float vert  = currentRadius * std::sin(currentPitch);
        camPos = Vec3{
            lookAt.x - fx * horiz,
            lookAt.y - fy * horiz,
            lookAt.z + vert
        };
        fov = std::isfinite(gameplayFov) ? clampf(gameplayFov, 40.0f, 85.0f) : 56.0f;
        hasPose = true;
        resume();
    }

    void resume() {
        timeWithoutViewport = 0.0f;
        active = true;
        renderConfirmed = false;
    }

    void disable() {
        shvi::invoke<std::int32_t>(kPublishCoopView, static_cast<const CoopCameraView*>(nullptr),
                                  static_cast<CoopCameraView*>(nullptr));
        active = false;
        renderConfirmed = false;
        shvi::api()->log("story_probe: coop camera released to gameplay");
    }

    void update_group(const std::vector<Vec3>& positions) {
        if (positions.empty()) return;
        float minX = positions[0].x, maxX = positions[0].x;
        float minY = positions[0].y, maxY = positions[0].y;
        float minZ = positions[0].z, maxZ = positions[0].z;
        for (std::size_t i = 1; i < positions.size(); ++i) {
            minX = std::min(minX, positions[i].x);
            maxX = std::max(maxX, positions[i].x);
            minY = std::min(minY, positions[i].y);
            maxY = std::max(maxY, positions[i].y);
            minZ = std::min(minZ, positions[i].z);
            maxZ = std::max(maxZ, positions[i].z);
        }
        groupCenter = Vec3{(minX + maxX) * 0.5f, (minY + maxY) * 0.5f, (minZ + maxZ) * 0.5f};
        float maxD2 = 0.0f;
        for (const Vec3& p : positions) {
            maxD2 = std::max(maxD2, dist_sq(groupCenter, p));
        }
        groupSpread = std::sqrt(maxD2);
    }

    void update(const std::vector<Vec3>& positions, float dt,
                bool hasGameplayRot, Vec3 gameplayRotRad, bool lookingBehind) {
        update_group(positions);
        if (hasGameplayRot && finite(gameplayRotRad) && !lookingBehind) {
            yawRad = wrap_rad(gameplayRotRad.z);
            userPitchOffset = clampf(-gameplayRotRad.x - 0.20f, -0.30f, 0.55f);
        }

        Vec3 desiredLook{groupCenter.x, groupCenter.y, groupCenter.z + 0.65f};
        float effSpread = clampf(groupSpread, 0.0f, 24.0f);
        float targetRadius, targetPitch, targetFov;
        if (style == Classic) {
            // San Andreas Co-Op style zoom & elevation curve, orbited by the protagonist's camera
            float baseDist   = clampf(5.8f + effSpread * 1.45f, 5.8f, 34.0f);
            float baseHeight = clampf(2.5f + effSpread * 0.72f, 2.5f, 19.5f);
            targetFov    = clampf(55.0f + effSpread * 0.45f, 55.0f, 68.0f);
            targetRadius = std::hypot(baseDist, baseHeight);
            targetPitch  = clampf(std::atan2(baseHeight, baseDist) + userPitchOffset, 0.10f, 1.15f);
        } else {
            // Smart: the distance that frames everyone, higher as the group spreads, pulled in front of
            // walls. Aerial: looking almost straight down from high enough to see the whole group.
            const bool aerial = style == Aerial;
            targetFov   = aerial ? 50.0f : clampf(52.0f + effSpread * 0.35f, 52.0f, 64.0f);
            targetPitch = aerial ? 1.22f : clampf(0.36f + effSpread * 0.014f + userPitchOffset, 0.10f, 1.15f);
            const float fit = coop_tracking::frame_distance(positions, desiredLook, yawRad, targetPitch,
                                                            targetFov, coop_tracking::kAspect, 0.78f);
            targetRadius = aerial ? clampf(fit * 1.05f, 18.0f, 150.0f) : clampf(fit, 5.5f, 60.0f);
            if (!aerial && canProbe) {
                probeTimer -= dt;
                bool wall = false;
                Vec3 at{};
                if (wallTest.read(wall, at)) {
                    obstacleRadius = wall ? std::max(2.0f, std::sqrt(dist_sq(desiredLook, at)) - 0.4f) : 1e9f;
                }
                if (probeTimer <= 0.0f) {
                    probeTimer = 0.1f;
                    const float horiz = targetRadius * std::cos(targetPitch);
                    wallTest.ask(desiredLook, Vec3{desiredLook.x + std::sin(yawRad) * horiz, desiredLook.y - std::cos(yawRad) * horiz,
                                                   desiredLook.z + targetRadius * std::sin(targetPitch)}, probeIgnore, 7);
                }
                targetRadius = std::min(targetRadius, obstacleRadius);
            }
        }

        float posAlpha   = 1.0f - std::exp(-5.5f * dt);
        float pitchAlpha = 1.0f - std::exp(-12.0f * dt);
        lookAt = lerp_vec3(lookAt, desiredLook, posAlpha);
        // Closing in on a wall is fast, so the camera does not sit inside it for half a second
        const float radiusAlpha = targetRadius < currentRadius - 0.5f && style == Smart
            ? 1.0f - std::exp(-14.0f * dt) : posAlpha;
        currentRadius = currentRadius + (targetRadius - currentRadius) * radiusAlpha;
        currentPitch  = currentPitch  + (targetPitch  - currentPitch)  * pitchAlpha;
        fov = fov + (targetFov - fov) * posAlpha;

        float fx = -std::sin(yawRad);
        float fy =  std::cos(yawRad);
        float horiz = currentRadius * std::cos(currentPitch);
        float vert  = currentRadius * std::sin(currentPitch);
        camPos = Vec3{
            lookAt.x - fx * horiz,
            lookAt.y - fy * horiz,
            lookAt.z + vert
        };

        publish_view(dt);
    }

    void publish_view(float dt) {
        Vec3 forward, right, up;
        if (build_cam_basis_3d(camPos, lookAt, forward, right, up)) {
            const CoopCameraView view{{{right.x, right.y, right.z, 0.0f},
                                       {forward.x, forward.y, forward.z, 0.0f},
                                       {up.x, up.y, up.z, 0.0f},
                                       {camPos.x, camPos.y, camPos.z, 1.0f}}, fov};
            if (shvi::invoke<std::int32_t>(kPublishCoopView, &view, &renderedView) == kCoopViewApplied) {
                if (!renderConfirmed) shvi::api()->log("story_probe: coop gameplay viewport updated");
                renderConfirmed = true;
                timeWithoutViewport = 0.0f;
                return;
            }
        }
        // dt is capped by the script loop; a suspended or stalled frame
        // does not spend the camera's retry window.
        timeWithoutViewport += dt;
        if (timeWithoutViewport >= 1.5f) {
            shvi::api()->log("story_probe: no gameplay viewport accepted the coop view");
            disable();
            set_status("CAM COOP: esperando que vuelva la vista compartida");
        }
    }

    void get_movement_basis(float& fx, float& fy, float& rx, float& ry) const {
        const auto& forward = renderedView.pose[1];
        const float length = std::hypot(forward[0], forward[1]);
        if (length > 0.001f && std::isfinite(length)) {
            fx = forward[0] / length;
            fy = forward[1] / length;
        } else {
            fx = -std::sin(yawRad);
            fy =  std::cos(yawRad);
        }
        rx = fy;
        ry = -fx;
    }
};

// TwinPort independent views: each player's HUD made from that player's own camera and drawn in
// that player's own picture. The title's GET_SCREEN_COORD_FROM_WORLD_COORD follows the camera of
// the tick being built, which alternates between the views, so the views project here instead.
namespace view_hud {
struct Camera {
    Vec3 pos{}, fwd{}, right{}, up{};
    float fovDeg = 0.0f;  // vertical, as the title's cameras and the second view's
    bool ok = false;
};
// shortcut: the frames are taken as 16:9 (VODKA's output); another aspect needs the runner's frame size.
constexpr float kFrameAspect = 16.0f / 9.0f;

inline float dot3(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// A world point in the view's whole frame (0..1, top left). False behind the camera.
inline bool project(const Camera& c, Vec3 p, float& sx, float& sy) {
    if (!c.ok || !finite(p)) return false;
    const Vec3 d{p.x - c.pos.x, p.y - c.pos.y, p.z - c.pos.z};
    const float z = dot3(d, c.fwd);
    const float t = std::tan(c.fovDeg * 0.5f * 0.0174532925f);
    if (!(z > 0.05f) || !(t > 0.0f)) return false;
    sx = 0.5f + 0.5f * dot3(d, c.right) / (z * t * kFrameAspect);
    sy = 0.5f - 0.5f * dot3(d, c.up) / (z * t);
    return std::isfinite(sx) && std::isfinite(sy);
}

// rotRad: GET_GAMEPLAY_CAM_ROT(2), in radians in this title (x pitch, z heading).
inline Camera from_rotation(Vec3 pos, Vec3 rotRad, float fovDeg) {
    Camera c;
    const float yaw = rotRad.z, pitch = rotRad.x;
    const Vec3 look{pos.x - std::sin(yaw) * std::cos(pitch), pos.y + std::cos(yaw) * std::cos(pitch),
                    pos.z + std::sin(pitch)};
    c.pos = pos;
    c.fovDeg = fovDeg;
    c.ok = finite(pos) && finite(rotRad) && fovDeg > 1.0f && fovDeg < 170.0f &&
           build_cam_basis_3d(pos, look, c.fwd, c.right, c.up);
    return c;
}

// Where one view's picture sits in the window the overlay draws on. The HUD of a view is laid out
// in design units (a 16:9 screen is 1 x 1, as the classic HUD), its picture spanning w x h of them;
// `place` takes it to the window. layout: 0 one view per output, 1 top and bottom, 2 side by side
// (the runner's split: the first player on top or on the left, each half the centre band of its
// frame unless `whole`).
struct Region {
    float cropX = 0, cropY = 0, cropW = 1, cropH = 1;  // the part of the frame shown, 0..1
    float x = 0, y = 0;                                 // the picture's corner in the window, 0..1
    float sx = 1, sy = 1;                               // window units per design unit
    float w = 1, h = 1;                                 // the picture in design units

    // A point of the frame (0..1) to the picture (0..1); false outside the part shown.
    bool shown(float fx, float fy, float& px, float& py) const {
        px = (fx - cropX) / cropW;
        py = (fy - cropY) / cropH;
        return px >= 0.0f && px <= 1.0f && py >= 0.0f && py <= 1.0f;
    }
};

inline Region region(unsigned layout, bool whole, int view) {
    Region r;
    float pw = 1, ph = 1, aspect = kFrameAspect;  // the picture's share of the window, the window's aspect
    if (layout == 2) {
        pw = 0.5f;
        r.x = view ? 0.5f : 0.0f;
        if (whole) aspect *= 2.0f;
        else r.cropX = 0.25f, r.cropW = 0.5f;
    } else if (layout == 1) {
        ph = 0.5f;
        r.y = view ? 0.5f : 0.0f;
        if (whole) aspect *= 0.5f;
        else r.cropY = 0.25f, r.cropH = 0.5f;
    }
    // Sizes as on a 16:9 screen fitted in the picture's pixels: text and boxes keep their shape.
    const float s = std::min(ph, pw * aspect / kFrameAspect);
    r.sy = s;
    r.sx = s * kFrameAspect / aspect;
    r.w = pw / r.sx;
    r.h = ph / r.sy;
    return r;
}

// A view's HUD, in design units, into the window.
inline void place(shvi::ui::DrawList& out, const shvi::ui::DrawList& in, const Region& r) {
    for (auto c : in) {
        c.x = r.x + c.x * r.sx;
        c.y = r.y + c.y * r.sy;
        c.w *= r.sx;
        c.h *= r.sy;
        c.scale *= r.sy;
        out.push_back(std::move(c));
    }
}

// TwinPort Labs Remote: the runner sends the second player's frames before the overlay draws, so
// that player's HUD goes to the remote client, which draws it over its picture. One line per item,
// in the frame's 0..1: "R x y w h rrggbbaa" or "T x y scale font align rrggbbaa text".
inline std::string serialize(const shvi::ui::DrawList& list) {
    std::string out;
    char line[96];
    for (const auto& c : list) {
        const unsigned rgba = (unsigned(c.color.r) << 24) | (unsigned(c.color.g) << 16) | (unsigned(c.color.b) << 8) | c.color.a;
        if (c.kind == shvi::ui::DrawCmd::Rect) {
            std::snprintf(line, sizeof(line), "R %.4f %.4f %.4f %.4f %08x\n", c.x, c.y, c.w, c.h, rgba);
            out += line;
        } else if (!c.text.empty()) {
            std::snprintf(line, sizeof(line), "T %.4f %.4f %.4f %d %d %08x ", c.x, c.y, c.scale, c.font,
                          static_cast<int>(c.align), rgba);
            out += line;
            for (char ch : c.text) out += ch == '\n' || ch == '\r' ? ' ' : ch;
            out += '\n';
        }
    }
    return out;
}

// Local\TwinPortSecondViewHud: magic "TPHD", sequence (odd while writing), GetTickCount64, length,
// then the text. The host (labs/remote/remote_hud.py) forwards it while it is younger than 250 ms.
inline void publish_remote(const shvi::ui::DrawList& list) {
    struct Page {
        std::atomic<std::uint32_t> magic, sequence;
        std::atomic<std::uint64_t> tick;
        std::uint32_t length, reserved;
        char text[65536 - 24];
    };
    static Page* page = nullptr;
    static std::uint64_t nextOpen = 0;
    if (!page) {
        const auto now = GetTickCount64();
        if (now < nextOpen) return;
        nextOpen = now + 2000;
        void* mapping = CreateFileMappingW(reinterpret_cast<void*>(-1) /* page file */, nullptr, 0x04 /* PAGE_READWRITE */,
                                           0, sizeof(Page), L"Local\\TwinPortSecondViewHud");
        if (!mapping) return;
        page = static_cast<Page*>(MapViewOfFile(mapping, 0x0002 /* FILE_MAP_WRITE */, 0, 0, sizeof(Page)));
        CloseHandle(mapping);  // the view keeps the mapping alive
        if (!page) return;
    }
    std::string body = serialize(list);
    if (body.size() > sizeof(page->text)) {
        const auto cut = body.rfind('\n', sizeof(page->text) - 1);
        body.resize(cut == std::string::npos ? 0 : cut + 1);
    }
    const std::uint32_t seq = (page->sequence.load(std::memory_order_relaxed) | 1u) + 2u;  // odd: writing
    page->sequence.store(seq, std::memory_order_release);
    std::memcpy(page->text, body.data(), body.size());
    page->length = static_cast<std::uint32_t>(body.size());
    page->tick.store(GetTickCount64(), std::memory_order_release);
    page->magic.store(0x44485054u, std::memory_order_release);  // "TPHD"
    page->sequence.store(seq + 1u, std::memory_order_release);
}
}  // namespace view_hud

constexpr auto kPublishSecondView = shvi::sdk::EngineHash("VI_COOP_SECOND_VIEW");
constexpr auto kLocalPedLod = shvi::sdk::EngineHash("VI_COOP_LOCAL_PED");  // labs: P2's character for the LOD rule
constexpr auto kViewHistory = shvi::sdk::EngineHash("VI_COOP_VIEW_HISTORY");

// TwinPort, experimental: the second player's own camera, orbiting the first
// clone. ScriptHook renders it on one game tick in `period` and the runner
// shows those frames in the second player's half of the window (split
// screen) or sends them to a separate viewer. The first player keeps the
// game's own camera. Set TWINPORT_SECOND_VIEW=2..8, or write that number in
// twinport-second-view.cfg at the package root, then optionally a layout
// word (top-bottom, the default; side-by-side; viewer), whole (each view
// rendered whole with its own projection, in its half of a window twice as
// wide or as tall: "2 side-by-side whole" with the game at 2560x1440 fills
// a 5120x1440 screen with two 16:9 views) and keep-history (each view keeps
// its DLSS history instead of starting it again), e.g. "2 side-by-side".
// options 7 looks through glass and see-through things (aim, sight); 4 stops on them (camera).
bool probe_line(Vec3 from, Vec3 to, Ref ignore, Vec3& at, Ref* what = nullptr, int options = 7, bool* completed = nullptr);

struct SecondView {
    int period = 0;
    bool supported = false;
    bool running = false;
    bool hasPose = false;
    bool hasYaw = false;  // kept when the view stops: it comes back facing where the player left it
    float yawRad = 0.0f;
    float pitch = 0.12f;  // of the camera above the player: positive looks down
    float stickRight = 0.0f;
    float stickUp = 0.0f;
    bool stickFresh = false;
    bool aimHeld = false, behindHeld = false;
    Ref vehicle{};  // the one the second player rides, seen from further back, its turns followed
    float vehicleHeading = 0.0f;
    float stickIdle = 0.0f;
    Vec3 lookAt{0, 0, 0};
    Vec3 camPos{0, 0, 0};
    std::int32_t lastResult = 0;
    using SplitLayout = void (*)(unsigned, unsigned);
    SplitLayout setLayout = nullptr;
    // How the runner shows the game's interface in the split, all of it in the first player's half: 1 they aim
    // (crosshair in the middle of the half), 4 their weapon wheel is open, 8 a menu of the game covers the
    // screen. Told at every tick: scripts stand still in a pause, and the runner takes the silence for one.
    // The answer: 2 the wheel is open, 1 it is not, 0 unknown.
    using Interface = unsigned (*)(unsigned);
    Interface setInterface = nullptr;
    unsigned tell_interface(bool aiming, bool wheel, bool paused) {
        return setInterface ? setInterface((aiming ? 1u : 0u) | (wheel ? 4u : 0u) | (paused ? 8u : 0u)) : 0u;
    }
    // Where the sound is heard from: 0 as the game does, 1 player 1, 2 player 2; both cameras' positions.
    using Listener = void (*)(unsigned, const float*);
    Listener setListener = nullptr;
    // The first player's minimap in percent; bit 0: the light's history kept per player.
    using Options = void (*)(unsigned, unsigned);
    Options setOptions = nullptr;
    // The player on that pad pauses the title.
    using Pause = void (*)(unsigned);
    Pause pauseBy = nullptr;
    bool recentre = false;  // back behind the car when the stick is left alone
    void hear_from(unsigned mode, Vec3 first, Vec3 second) {
        if (!setListener) return;
        const float at[6]{first.x, first.y, first.z, second.x, second.y, second.z};
        setListener(mode, at);
    }
    unsigned layout = 1;  // 0 viewer, 1 top and bottom, 2 side by side
    bool wholeViews = false;
    bool keepHistory = false;
    // TwinPort Labs Remote, single-computer test: this local controller (1..4) is ignored here
    // because the remote client reads it ("remote-hide-pad 2").
    int hidePad = 0;
    // TwinPort Labs (R1): the runner keeps each view's state on the card apart.
    bool swapState = false;
    // TwinPort Labs, image tests ("test-camera N"): the second view made from the first player's
    // camera, as the bench's views: 1 the same camera, 2 1.5 m aside and 15 degrees, 3 turned round.
    int testCamera = 0;
    // The camera last given to the runner: the second player's HUD is projected with it.
    view_hud::Camera shown;
    // What the camera turns around, above the position of the player or of their vehicle.
    static constexpr float kFootAnchor = 0.65f, kRideAnchor = 0.9f;
    // Set by the caller, as for the shared camera: the shape test exists, and the player it ignores.
    bool canProbe = false;
    Ref probeIgnore{};
    float radius = 0.0f;  // 0: at its place at once
    bool walled = false;  // the last wall test met one, this far
    float wallAt = 0.0f;
    LineTest wallTest;

    // Where a camera stands from its player, along its own axes, and its field of view. Those of the first
    // player's camera are read as they play (on foot, aiming, in a vehicle), so both views are framed alike,
    // whatever camera distance is chosen in the game's settings; these values serve until then.
    struct Rig {
        float back, side, rise, fov;
        bool known = false;
    };
    Rig walk{3.0f, 0.35f, 0.15f, 55.0f}, aim{1.5f, 0.50f, 0.10f, 42.0f}, ride{6.0f, 0.0f, 0.4f, 55.0f};
    Rig rig = walk;
    Rig* learning = nullptr;
    float learnedFor = 0.0f;

    // The first player's camera, seen from `anchor`: the point this camera turns around for its own player.
    void learn(const view_hud::Camera& cam, Vec3 anchor, bool aiming, bool riding, float dt) {
        Rig* now = riding ? (aiming ? nullptr : &ride) : aiming ? &aim : &walk;
        if (now != learning) learning = now, learnedFor = 0.0f;
        learnedFor += dt;
        // Not while the game's camera still moves from one place to the other.
        if (!now || learnedFor < 0.7f || !cam.ok || !finite(anchor)) return;
        const Vec3 d{cam.pos.x - anchor.x, cam.pos.y - anchor.y, cam.pos.z - anchor.z};
        const Rig seen{-view_hud::dot3(d, cam.fwd), view_hud::dot3(d, cam.right), view_hud::dot3(d, cam.up), cam.fovDeg, true};
        // First person, a scope, a scene's camera: keep the last one of this kind.
        if (seen.back < 0.6f || seen.back > (riding ? 14.0f : 7.0f) || std::fabs(seen.side) > 1.6f ||
            seen.rise < -1.5f || seen.rise > 3.0f || seen.fov < 20.0f || seen.fov > 100.0f) return;
        if (!now->known) {
            *now = seen;
            char line[160];
            std::snprintf(line, sizeof(line), "story_probe: P2 camera as P1's %s: back %.2f side %.2f rise %.2f fov %.1f",
                          now == &ride ? "in a vehicle" : now == &aim ? "aiming" : "on foot",
                          seen.back, seen.side, seen.rise, seen.fov);
            shvi::api()->log(line);
            return;
        }
        // Closer only slowly: a wall behind the first player says nothing about the second.
        const float quick = 1.0f - std::exp(-4.0f * dt), slow = 1.0f - std::exp(-0.3f * dt);
        const float k = seen.back > now->back ? quick : slow;
        now->back += (seen.back - now->back) * k;
        now->side += (seen.side - now->side) * k;
        now->rise += (seen.rise - now->rise) * k;
        now->fov += (seen.fov - now->fov) * k;
    }
    unsigned runner_flags(bool keep) const { return (keep ? 1u : 0u) | (swapState ? 2u : 0u); }

    // The runner's layout: 3 and 4 are side by side and top and bottom with whole views.
    // Whole views only side by side: top and bottom whole (2560x2880) would be a thin strip on a 32:9 screen.
    unsigned runner_layout() const { return wholeViews && layout == 2 ? 3u : layout; }
    bool layoutKeyWasDown = false;

    void configure(bool engineHasIt) {
        char value[8]{};
        const auto length = GetEnvironmentVariableA("TWINPORT_SECOND_VIEW", value, sizeof(value));
        int asked = length > 0 && length < sizeof(value) ? std::atoi(value) : 0;
        // Or a file at the package root, for a launcher that does not pass the environment.
        if (!asked) {
            const auto root = coop_input::PackageRoot();
            std::ifstream file(root.empty() ? std::filesystem::path{} : root / "twinport-second-view.cfg");
            if (file) file >> asked;
            for (std::string word; file >> word;) {
                if (word == "viewer") layout = 0;
                else if (word == "top-bottom") layout = 1;
                else if (word == "side-by-side") layout = 2;
                else if (word == "keep-history") keepHistory = true;
                else if (word == "swap-state") swapState = true;
                else if (word == "whole") wholeViews = true;
                else if (word == "remote-hide-pad") file >> hidePad;
                else if (word == "bench") bench.asked = true;
                else if (word == "test-camera") file >> testCamera;
            }
        }
        period = asked >= 2 && asked <= 8 ? asked : 0;
        supported = engineHasIt;
        if (period) {
            setLayout = reinterpret_cast<SplitLayout>(
                GetProcAddress(GetModuleHandleA(nullptr), "vodka_coop_split_layout"));
            if (setLayout) setLayout(runner_layout(), runner_flags(keepHistory));
            setInterface = reinterpret_cast<Interface>(GetProcAddress(GetModuleHandleA(nullptr), "vodka_coop_interface"));
            setListener = reinterpret_cast<Listener>(GetProcAddress(GetModuleHandleA(nullptr), "vodka_coop_listener"));
            setOptions = reinterpret_cast<Options>(GetProcAddress(GetModuleHandleA(nullptr), "vodka_coop_options"));
            pauseBy = reinterpret_cast<Pause>(GetProcAddress(GetModuleHandleA(nullptr), "vodka_coop_pause"));
            if (!setInterface) shvi::api()->log("story_probe: this vodka-coop.exe cannot arrange the interface in the split");
            char line[256];
            std::snprintf(line, sizeof(line),
                          "story_probe: TwinPort second view asked, one tick in %d, layout %u%s%s%s (%s, runner %s)", period,
                          layout, wholeViews ? ", whole views" : "", keepHistory ? ", DLSS history kept" : "",
                          swapState ? ", state swapped per view" : "",
                          supported ? "engine function present" : "engine function missing",
                          setLayout ? "takes the layout" : "without layout");
            shvi::api()->log(line);
            if (testCamera) {
                std::snprintf(line, sizeof(line), "story_probe: TwinPort test camera %d (second view from the first player's camera)", testCamera);
                shvi::api()->log(line);
            }
        }
    }

    bool on() const { return period != 0 && supported; }

    // Menu: top and bottom <-> side by side during the game, and the word in twinport-second-view.cfg,
    // which the launcher reads, so the next game starts the same way.
    void swap_layout() {
        if (!on() || !setLayout || layout == 0) return;
        layout = layout == 1 ? 2 : 1;
        setLayout(runner_layout(), runner_flags(keepHistory));
        const auto root = coop_input::PackageRoot();
        bool saved = false;
        if (!root.empty()) {
            const auto path = root / "twinport-second-view.cfg";
            std::string text;
            if (std::ifstream in{path}; in) text.assign(std::istreambuf_iterator<char>(in), {});
            const char* from = layout == 2 ? "top-bottom" : "side-by-side";
            const char* to = layout == 2 ? "side-by-side" : "top-bottom";
            if (const auto at = text.find(from); at != std::string::npos) {
                text.replace(at, std::strlen(from), to);
                auto tmp = path;
                tmp += ".tmp";
                if (std::ofstream out{tmp, std::ios::binary | std::ios::trunc}; out << text) {
                    out.close();
                    std::error_code error;
                    std::filesystem::rename(tmp, path, error);  // replaces the old file
                    saved = !error;
                }
            }
        }
        char line[128];
        std::snprintf(line, sizeof(line), "story_probe: TwinPort split %s (menu)%s",
                      layout == 1 ? "top and bottom" : "side by side", saved ? ", kept for the next game" : ", not saved");
        shvi::api()->log(line);
    }

    // F11 swaps the split between top and bottom and side by side (F9 is
    // VODKA's performance panel). For the image tests: Shift+F11 keeps or
    // restarts each view's DLSS history, Ctrl+F11 cycles the title's last
    // camera (kept per view, shared, cut every frame).
    int cameraHistory = 0;
    void poll_layout_key() {
        const bool down = key_down(0x7A);  // VK_F11
        if (down && !layoutKeyWasDown) {
            char line[128];
            if (key_down(0x11)) {
                cameraHistory = (cameraHistory + 1) % 3;
                const auto result = shvi::invoke<std::int32_t>(kViewHistory, static_cast<std::int32_t>(cameraHistory));
                std::snprintf(line, sizeof(line), "story_probe: TwinPort last camera mode %d, result %d (Ctrl+F11)",
                              cameraHistory, static_cast<int>(result));
                shvi::api()->log(line);
            } else if (setLayout && key_down(0x12)) {  // Alt+F11: R1 on or off
                swapState = !swapState;
                setLayout(runner_layout(), runner_flags(keepHistory));
                std::snprintf(line, sizeof(line), "story_probe: TwinPort state swap per view %s (Alt+F11)",
                              swapState ? "on" : "off");
                shvi::api()->log(line);
            } else if (setLayout && layout != 0) {
                if (key_down(0x10)) keepHistory = !keepHistory;
                else layout = layout == 1 ? 2 : 1;
                setLayout(runner_layout(), runner_flags(keepHistory));
                std::snprintf(line, sizeof(line), "story_probe: TwinPort split %s%s, DLSS history %s (F11)",
                              layout == 1 ? "top and bottom" : "side by side", wholeViews ? ", whole views" : "",
                              keepHistory ? "kept per view" : "restarted every frame");
                shvi::api()->log(line);
            }
        }
        layoutKeyWasDown = down;
    }

    // The second player's sticks this tick. The right stick turns the camera, more finely while aiming, on
    // foot or from a vehicle: the shot goes to the middle of the view.
    void take_input(float right, float up, bool aiming, bool behind) {
        const auto fine = [&](float v) { return aiming ? v * (0.25f + 0.35f * std::fabs(v)) : v; };
        stickRight = fine(right);
        stickUp = fine(up);
        aimHeld = aiming;
        behindHeld = behind && !aiming;
        stickFresh = true;
    }

    void basis(float& fx, float& fy, float& rx, float& ry) const {
        fx = -std::sin(yawRad);
        fy = std::cos(yawRad);
        rx = fy;
        ry = -fx;
    }

    void update(Vec3 target, float headingDeg, bool hasHeading, float dt, Ref riding = {}, float speed = 0.0f) {
        if (!on() || !finite(target)) return;
        if (testCamera >= 1 && testCamera <= 3) {
            publish_from_main(testCamera, A::GET_GAMEPLAY_CAM_COORD(), A::GET_GAMEPLAY_CAM_ROT(2));
            return;
        }
        if (!hasPose) {
            if (!hasYaw) yawRad = hasHeading && std::isfinite(headingDeg) ? wrap_rad(headingDeg * 0.0174532925f) : 0.0f;
            hasYaw = true;
            lookAt = Vec3{target.x, target.y, target.z + kFootAnchor};
            radius = 0.0f;
            walled = false;
            hasPose = true;
        }
        if (!stickFresh) stickRight = stickUp = 0.0f, aimHeld = behindHeld = false;
        stickFresh = false;
        const bool inVehicle = valid(riding) && hasHeading && std::isfinite(headingDeg);
        if (inVehicle) {
            const float heading = wrap_rad(headingDeg * 0.0174532925f);
            stickIdle = !recentre || stickRight != 0.0f || stickUp != 0.0f || aimHeld ? 0.0f : stickIdle + dt;
            yawRad = coop_tracking::ride_yaw(yawRad, same(vehicle, riding) ? vehicleHeading : heading, heading,
                                             stickIdle, speed, dt);
            vehicleHeading = heading;
        }
        vehicle = inVehicle ? riding : Ref{};
        yawRad = wrap_rad(yawRad - stickRight * 2.6f * dt);
        pitch = clampf(pitch - stickUp * 1.6f * dt, -0.95f, 1.10f);
        const bool aimRig = aimHeld && !inVehicle;
        const Vec3 desired{target.x, target.y, target.z + (inVehicle ? kRideAnchor : kFootAnchor)};
        lookAt = lerp_vec3(lookAt, desired, 1.0f - std::exp((inVehicle || aimRig ? -30.0f : -12.0f) * dt));
        // Aiming from a vehicle: closer and beside it, so the car does not fill the middle of the view.
        const Rig lean{ride.back * 0.65f, 0.9f, std::max(ride.rise, 0.5f), aim.fov + 8.0f};
        const Rig& to = inVehicle ? (aimHeld ? lean : ride) : aimRig ? aim : walk;
        const float move = radius > 0.0f ? 1.0f - std::exp(-12.0f * dt) : 1.0f;
        rig.back += (to.back - rig.back) * move;
        rig.side += (to.side - rig.side) * move;
        rig.rise += (to.rise - rig.rise) * move;
        rig.fov += (to.fov - rig.fov) * move;
        const float yaw = inVehicle && behindHeld ? yawRad + kPi : yawRad;
        const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        const Vec3 forward{-sy * cp, cy * cp, -sp}, right{cy, sy, 0.0f}, up{-sy * sp, cy * sp, cp};
        const Vec3 off{-forward.x * rig.back + right.x * rig.side + up.x * rig.rise,
                       -forward.y * rig.back + right.y * rig.side + up.y * rig.rise,
                       -forward.z * rig.back + right.z * rig.side + up.z * rig.rise};
        const float full = std::max(0.5f, std::sqrt(view_hud::dot3(off, off)));
        const Vec3 dir{off.x / full, off.y / full, off.z / full};
        // Pulled in front of walls (fast), back out slowly, as the shared camera does; passers-by do not count.
        bool wall = false;
        Vec3 at{};
        if (wallTest.read(wall, at)) walled = wall, wallAt = wall ? std::sqrt(dist_sq(lookAt, at)) : 0.0f;
        const float want = canProbe && walled ? clampf(wallAt - 0.3f, 0.4f, full) : full;
        if (canProbe) wallTest.ask(lookAt, Vec3{lookAt.x + off.x, lookAt.y + off.y, lookAt.z + off.z}, probeIgnore, 4);
        if (radius <= 0.0f) radius = want;
        radius += (want - radius) * (1.0f - std::exp((want < radius ? -30.0f : -6.0f) * dt));
        camPos = Vec3{lookAt.x + dir.x * radius, lookAt.y + dir.y * radius, lookAt.z + dir.z * radius};
        publish(camPos, forward, right, up, rig.fov);
    }

    void publish(Vec3 pos, Vec3 forward, Vec3 right, Vec3 up, float fov) {
        const CoopCameraView view{{{right.x, right.y, right.z, 0.0f},
                                   {forward.x, forward.y, forward.z, 0.0f},
                                   {up.x, up.y, up.z, 0.0f},
                                   {pos.x, pos.y, pos.z, 1.0f}}, fov};
        const auto result = shvi::invoke<std::int32_t>(kPublishSecondView, &view, static_cast<std::int32_t>(period));
        shown = {pos, forward, right, up, fov, result == SHVI_OK};
        if (result != lastResult) {
            char line[96];
            std::snprintf(line, sizeof(line), "story_probe: TwinPort second view publish result %d", static_cast<int>(result));
            shvi::api()->log(line);
            lastResult = result;
        }
        running = true;
    }

    void stop() {
        if (!running) return;
        shvi::invoke<std::int32_t>(kPublishSecondView, static_cast<const CoopCameraView*>(nullptr), std::int32_t{0});
        running = false;
        hasPose = false;
        shown = {};
        lastResult = 0;
        shvi::api()->log("story_probe: TwinPort second view stopped");
    }

    // Image bench (cfg word "bench", with LARP_CAPTURE set): alone, pads left
    // alone, one setting at a time, a second view made from the first
    // player's own camera, and 8 frames captured per setting for
    // tools/flicker-stats.py. Each phase checks its own capture (the runner
    // took the request, 8 new frames are on disk, the camera kept still, no
    // pad touched, no idle camera) and is tried twice before it is marked
    // invalid or failed. A panel on screen says where the bench is; it is
    // frozen while frames are taken. No second player can join meanwhile.
    enum class BenchStage { Off, Wait, Settle, Capture, Collect, Done };
    struct Bench {
        bool asked = false;
        BenchStage stage = BenchStage::Off;
        int phase = 0;
        int attempt = 0;
        int valid = 0;
        std::uint64_t stageMs = 0, lastMs = 0, scanMs = 0, pokeMs = 0;
        std::filesystem::path folder;
        std::vector<std::uint64_t> before;  // frame numbers on disk when the capture was asked
        Vec3 cam0{}, rot0{};
        float moved = 0.0f, turned = 0.0f;
        bool idle = false, touched = false;
        std::string note;          // the panel's last line
        shvi::ui::DrawList hud;    // drawn every tick by the caller
    } bench;

    struct BenchPhase {
        const char* name;
        int view;    // 0 none, 1 same camera, 2 1.5 m aside and 15 degrees, 3 turned round
        bool keep;   // DLSS history kept per view
        int camera;  // title's last camera: 0 per view, 1 shared, 2 cut every frame
    };
    static constexpr BenchPhase kBenchPhases[] = {
        {"solo-a", 0, false, 0},
        {"mirror-reset", 1, false, 0},
        {"mirror-keep", 1, true, 0},
        {"near-reset", 2, false, 0},
        {"near-keep", 2, true, 0},
        {"near-keep-shared", 2, true, 1},
        {"turned-reset", 3, false, 0},
        {"turned-keep", 3, true, 0},
        {"turned-keep-shared", 3, true, 1},
        {"turned-keep-cut", 3, true, 2},
        {"solo-b", 0, false, 0},
    };
    static constexpr int kBenchCount = static_cast<int>(std::size(kBenchPhases));
    static constexpr std::uint64_t kBenchWaitMs = 20000, kBenchSettleMs = 3500, kBenchTakeMs = 3000,
                                   kBenchCollectMs = 12000, kBenchFrames = 8;
    static constexpr float kBenchMaxMoveM = 0.10f, kBenchMaxTurnDeg = 1.0f;

    bool bench_active() const { return bench.asked && on() && bench.stage != BenchStage::Done; }

    // Numbers n of the frame-<n>.png files in the folder, sorted.
    static std::vector<std::uint64_t> frame_numbers(const std::filesystem::path& folder) {
        std::vector<std::uint64_t> out;
        try {
            for (const auto& entry : std::filesystem::directory_iterator(folder)) {
                const auto name = entry.path().filename().string();
                if (name.size() <= 10 || name.rfind("frame-", 0) != 0 || name.compare(name.size() - 4, 4, ".png") != 0)
                    continue;
                const auto digits = name.substr(6, name.size() - 10);
                if (digits.size() < 19 && digits.find_first_not_of("0123456789") == std::string::npos)
                    out.push_back(std::stoull(digits));
            }
        } catch (const std::exception&) {
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    // The longest run of consecutive numbers in `now` that were not in `before`.
    static std::uint64_t new_run(const std::vector<std::uint64_t>& now, const std::vector<std::uint64_t>& before,
                                 std::uint64_t& first, std::uint64_t& last) {
        std::uint64_t best = 0, start = 0, prev = 0;
        bool any = false;
        first = last = 0;
        for (const auto n : now) {
            if (std::binary_search(before.begin(), before.end(), n)) continue;
            if (!any || n != prev + 1) start = n;
            any = true;
            prev = n;
            if (n - start + 1 > best) best = n - start + 1, first = start, last = n;
        }
        return best;
    }

    void bench_panel(const std::string& status, const std::string& detail, float progress, bool error) {
        using Cmd = shvi::ui::DrawCmd;
        constexpr float x = 0.015f, y = 0.03f, w = 0.25f, h = 0.125f;
        const shvi::ui::Color accent = error ? shvi::ui::Color{235, 96, 84, 255} : shvi::ui::Color{218, 178, 96, 255};
        auto& d = bench.hud;
        d.clear();
        d.push_back({Cmd::Rect, x, y, w, h, {13, 14, 18, 205}, {}});
        d.push_back({Cmd::Rect, x, y, w, 0.0024f, accent, {}});
        d.push_back({Cmd::Text, x + 0.01f, y + 0.012f, 0, 0, {250, 248, 242, 255}, "Banc d'image TwinPort", 0.35f,
                     shvi::ui::font::Bold});
        d.push_back({Cmd::Text, x + 0.01f, y + 0.043f, 0, 0, accent, status});
        d.push_back({Cmd::Text, x + 0.01f, y + 0.072f, 0, 0, {170, 166, 156, 255}, detail, 0.30f});
        const float bx = x + 0.01f, bw = w - 0.02f, by = y + 0.105f;
        d.push_back({Cmd::Rect, bx, by, bw, 0.008f, {255, 255, 255, 40}, {}});
        d.push_back({Cmd::Rect, bx, by, bw * clampf(progress, 0.0f, 1.0f), 0.008f, accent, {}});
    }

    std::string phase_title(const char* what) const {
        char text[160];
        std::snprintf(text, sizeof(text), "Phase %d/%d : %s \xE2\x80\x94 %s", bench.phase + 1, kBenchCount,
                      kBenchPhases[bench.phase].name, what);
        return text;
    }

    void bench_finish(const char* why) {
        if (setLayout) setLayout(runner_layout(), runner_flags(keepHistory));
        shvi::invoke<std::int32_t>(kViewHistory, std::int32_t{0});
        cameraHistory = 0;
        stop();
        bench.stage = BenchStage::Done;
        char line[200];
        if (why) {
            std::snprintf(line, sizeof(line), "story_probe: TwinPort bench stopped: %s", why);
            shvi::api()->log(line);
            bench_panel("Banc impossible", why, 0.0f, true);
            return;
        }
        std::ofstream(bench.folder / "bench-phases.txt", std::ios::app)
            << "# done " << bench.valid << '/' << kBenchCount << " valid\n";
        std::snprintf(line, sizeof(line), "story_probe: TwinPort bench done, %d/%d phases valid, settings back to the cfg",
                      bench.valid, kBenchCount);
        shvi::api()->log(line);
        char status[96];
        std::snprintf(status, sizeof(status), "Banc termin\xC3\xA9" " \xE2\x80\x94 %d/%d phases valides", bench.valid,
                      kBenchCount);
        bench_panel(status, "Fermez le jeu puis le lanceur : l'analyse se lance seule.", 1.0f,
                    bench.valid < kBenchCount);
    }

    // One script tick alone (no clone). True while the bench drives the second view.
    bool bench_step(std::uint64_t nowMs, bool canPoke, bool idleCamera, bool padTouched) {
        auto& b = bench;
        if (!b.asked || !period || b.stage == BenchStage::Done) return false;
        char line[320];
        const auto log = [&](const char* text) { shvi::api()->log(text); };
        // A look input now and then: the title's idle camera stays away (as for the coop camera).
        const auto poke = [&]() {
            static bool left = false;
            left = !left;
            if (canPoke) A::SET_CONTROL_VALUE_NEXT_FRAME(0, 0xA987235Fu /* INPUT_LOOK_LR */, left ? -0.35f : 0.35f);
            b.pokeMs = nowMs;
        };
        const auto enter = [&](BenchStage stage) { b.stage = stage, b.stageMs = nowMs; };
        const auto settle = [&]() {
            const auto& p = kBenchPhases[b.phase];
            if (setLayout) setLayout(runner_layout(), runner_flags(p.keep));
            cameraHistory = p.camera;
            shvi::invoke<std::int32_t>(kViewHistory, static_cast<std::int32_t>(p.camera));
            poke();
            enter(BenchStage::Settle);
            std::snprintf(line, sizeof(line), "story_probe: TwinPort bench phase %d/%d %s, try %d", b.phase + 1,
                          kBenchCount, p.name, b.attempt + 1);
            log(line);
        };

        if (b.stage == BenchStage::Off) {
            if (!supported) {
                bench_finish("le jeu n'offre pas la seconde vue (fonction moteur absente).");
                return false;
            }
            if (!setLayout) {
                bench_finish("le runner ne prend pas la disposition (vodka_coop_split_layout absent).");
                return false;
            }
            char value[520]{};
            const auto length = GetEnvironmentVariableA("LARP_CAPTURE", value, sizeof(value));
            if (!length || length >= sizeof(value)) {
                bench_finish("LARP_CAPTURE absent : lancez le banc avec tools/bench-split.ps1.");
                return false;
            }
            b.folder = value;
            std::error_code ec;
            if (!std::filesystem::is_directory(b.folder, ec)) {
                bench_finish("le dossier LARP_CAPTURE n'existe pas.");
                return false;
            }
            std::ofstream header(b.folder / "bench-phases.txt", std::ios::trunc);
            header << "# idx name view keep camera status first last try idle moved_m turned_deg touched\n";
            if (!header) {
                bench_finish("bench-phases.txt ne peut pas \xC3\xAA" "tre \xC3\xA9" "crit.");
                return false;
            }
            enter(BenchStage::Wait);
            b.lastMs = nowMs;
            log("story_probe: TwinPort bench: starts in 20 s, touch nothing");
        }

        // The game paused or was in a menu: the current step starts again.
        if (nowMs - b.lastMs > 1000) {
            b.note = "Reprise apr\xC3\xA8s une pause.";
            if (b.stage == BenchStage::Wait) enter(BenchStage::Wait);
            else settle();
            log("story_probe: TwinPort bench paused, current step starts again");
        }
        b.lastMs = nowMs;

        if (b.stage == BenchStage::Wait) {
            if (padTouched) {
                if (nowMs - b.stageMs > 500) log("story_probe: TwinPort bench: a pad was touched, the wait starts again");
                enter(BenchStage::Wait);
                b.note = "Manette touch\xC3\xA9" "e : compte \xC3\xA0" " rebours relanc\xC3\xA9.";
            }
            if (nowMs - b.pokeMs >= 5000) poke();
            const auto left = (kBenchWaitMs - std::min(kBenchWaitMs, nowMs - b.stageMs) + 999) / 1000;
            char status[96];
            std::snprintf(status, sizeof(status), "D\xC3\xA9" "marrage dans %u s \xE2\x80\x94 posez la manette",
                          static_cast<unsigned>(left));
            bench_panel(status, b.note.empty() ? "Ne touchez plus \xC3\xA0" " rien jusqu'\xC3\xA0" " la fin du banc."
                                               : b.note, 0.0f, false);
            if (nowMs - b.stageMs < kBenchWaitMs) return false;
            b.phase = b.attempt = 0;
            b.note.clear();
            settle();
        }

        const auto& p = kBenchPhases[b.phase];
        const float base = static_cast<float>(b.phase) / kBenchCount, slice = 1.0f / kBenchCount;
        const Vec3 cam = A::GET_GAMEPLAY_CAM_COORD();
        const Vec3 rot = A::GET_GAMEPLAY_CAM_ROT(2);

        if (b.stage == BenchStage::Settle) {
            if (padTouched) {
                b.stageMs = nowMs;
                b.note = "Manette touch\xC3\xA9" "e : stabilisation relanc\xC3\xA9" "e.";
            }
            if (nowMs - b.pokeMs >= 5000) poke();
            const float part = static_cast<float>(nowMs - b.stageMs) / kBenchSettleMs;
            bench_panel(phase_title("stabilisation"),
                        b.note.empty() ? std::string("Ne touchez \xC3\xA0" " rien.") : b.note,
                        base + slice * 0.5f * clampf(part, 0.0f, 1.0f), false);
            if (nowMs - b.stageMs >= kBenchSettleMs && finite(cam) && finite(rot)) {
                b.before = frame_numbers(b.folder);
                b.cam0 = cam, b.rot0 = rot;
                b.moved = b.turned = 0.0f;
                b.idle = b.touched = false;
                std::ofstream request(b.folder / "now");
                if (!request) {
                    bench_finish("le fichier de demande de capture ne peut pas \xC3\xAA" "tre \xC3\xA9" "crit.");
                    return false;
                }
                request.close();
                enter(BenchStage::Capture);
                // Frozen until the frames are on disk: the panel is the same in all of them.
                bench_panel(phase_title("capture"), "Capture en cours, ne touchez \xC3\xA0" " rien.",
                            base + slice * 0.6f, false);
            }
        } else {
            // Capture and collect: how far the camera went since the request.
            if (finite(cam) && finite(rot)) {
                const float dx = cam.x - b.cam0.x, dy = cam.y - b.cam0.y, dz = cam.z - b.cam0.z;
                b.moved = std::max(b.moved, std::sqrt(dx * dx + dy * dy + dz * dz));
                const float turn = std::max({std::fabs(std::remainder(rot.x - b.rot0.x, 360.0f)),
                                             std::fabs(std::remainder(rot.z - b.rot0.z, 360.0f))});
                b.turned = std::max(b.turned, turn);
            }
            b.idle = b.idle || (idleCamera && A::IS_CINEMATIC_IDLE_CAM_RENDERING());
            b.touched = b.touched || padTouched;
            std::error_code ec;
            if (b.stage == BenchStage::Capture && !std::filesystem::exists(b.folder / "now", ec)) {
                enter(BenchStage::Collect);
                b.scanMs = 0;
            }
            bool over = false, taken = b.stage == BenchStage::Collect;
            std::uint64_t first = 0, last = 0, count = 0;
            if (b.stage == BenchStage::Capture && nowMs - b.stageMs >= kBenchTakeMs) {
                std::filesystem::remove(b.folder / "now", ec);
                over = true;
            }
            if (b.stage == BenchStage::Collect && nowMs - b.scanMs >= 500) {
                b.scanMs = nowMs;
                count = new_run(frame_numbers(b.folder), b.before, first, last);
                over = count >= kBenchFrames || nowMs - b.stageMs >= kBenchCollectMs;
            }
            if (over) {
                const bool still = b.moved < kBenchMaxMoveM && b.turned < kBenchMaxTurnDeg;
                const bool complete = count >= kBenchFrames;
                const bool ok = complete && still && !b.idle && !b.touched;
                const char* status = ok ? "ok" : complete ? "invalid" : "failed";
                std::ofstream(b.folder / "bench-phases.txt", std::ios::app)
                    << b.phase << ' ' << p.name << ' ' << p.view << ' ' << p.keep << ' ' << p.camera << ' ' << status
                    << ' ' << first << ' ' << last << ' ' << b.attempt + 1 << ' ' << b.idle << ' ' << b.moved << ' '
                    << b.turned << ' ' << b.touched << '\n';
                std::string why;
                if (!taken) why = "le runner n'a pas pris la demande de capture";
                else if (!complete) why = "moins de 8 images enregistr\xC3\xA9" "es";
                else if (b.touched) why = "manette touch\xC3\xA9" "e";
                else if (b.idle) why = "cam\xC3\xA9" "ra d'attente du jeu \xC3\xA0" " l'\xC3\xA9" "cran";
                else if (!still) why = "cam\xC3\xA9" "ra d\xC3\xA9" "plac\xC3\xA9" "e";
                std::snprintf(line, sizeof(line),
                              "story_probe: TwinPort bench phase %d/%d %s: %s, frames %llu..%llu (%llu), moved %.3f m, "
                              "turned %.2f deg, idle %d, touched %d%s%s",
                              b.phase + 1, kBenchCount, p.name, status, static_cast<unsigned long long>(first),
                              static_cast<unsigned long long>(last), static_cast<unsigned long long>(count), b.moved,
                              b.turned, b.idle ? 1 : 0, b.touched ? 1 : 0, why.empty() ? "" : ": ", why.c_str());
                log(line);
                if (ok) ++b.valid;
                if (!ok && b.attempt == 0) {
                    b.attempt = 1;
                    b.note = "Essai 2/2 : " + why + ".";
                    settle();
                } else {
                    b.note = ok ? std::string() : std::string("Phase pr\xC3\xA9" "c\xC3\xA9" "dente non valide : ") + why + ".";
                    b.attempt = 0;
                    if (++b.phase >= kBenchCount) {
                        bench_finish(nullptr);
                        return false;
                    }
                    settle();
                }
            }
        }

        const auto& now = kBenchPhases[b.phase];
        if (now.view == 0) {
            stop();
            return true;
        }
        publish_from_main(now.view, cam, rot);
        return true;
    }

    // The second view made from the first player's camera (bench and "test-camera").
    void publish_from_main(int view, Vec3 cam, Vec3 rot) {
        if (!finite(cam) || !finite(rot)) return;
        // The title returns camera rotations in radians.
        const float yaw = rot.z + (view == 2 ? 15.0f : view == 3 ? 180.0f : 0.0f) * 0.0174532925f;
        const float pitch = rot.x;
        const Vec3 look{-std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), std::sin(pitch)};
        Vec3 pos = cam;
        if (view == 2) {
            pos.x += std::cos(rot.z) * 1.5f;
            pos.y += std::sin(rot.z) * 1.5f;
        }
        Vec3 forward, right, up;
        if (!build_cam_basis_3d(pos, Vec3{pos.x + look.x, pos.y + look.y, pos.z + look.z}, forward, right, up)) return;
        publish(pos, forward, right, up, A::GET_GAMEPLAY_CAM_FOV());
    }
};

// Build exact 3D camera basis from (lookTarget - camPos)
bool build_cam_basis_3d(Vec3 camPos, Vec3 lookTarget, Vec3& outFwd, Vec3& outRight, Vec3& outUp) {
    Vec3 look{lookTarget.x - camPos.x, lookTarget.y - camPos.y, lookTarget.z - camPos.z};
    float len3 = std::sqrt(look.x * look.x + look.y * look.y + look.z * look.z);
    if (len3 < 0.1f) return false;
    outFwd = Vec3{look.x / len3, look.y / len3, look.z / len3};

    float rlen = std::sqrt(outFwd.x * outFwd.x + outFwd.y * outFwd.y);
    if (rlen < 0.001f) return false;
    outRight = Vec3{outFwd.y / rlen, -outFwd.x / rlen, 0.0f};

    outUp = Vec3{
        outRight.y * outFwd.z - outRight.z * outFwd.y,
        outRight.z * outFwd.x - outRight.x * outFwd.z,
        outRight.x * outFwd.y - outRight.y * outFwd.x
    };
    return true;
}

bool get_cam_rot_basis_2d(Vec3 rotRad, float& fx, float& fy, float& rx, float& ry) {
    if (!finite(rotRad)) return false;
    float yaw = rotRad.z;
    fx = -std::sin(yaw);
    fy =  std::cos(yaw);
    rx =  fy;
    ry = -fx;
    return true;
}

void get_screen_2d_basis_from_view(Vec3 camPos, Vec3 lookTarget, Ref player, bool hasForward,
                                   float& fx, float& fy, float& rx, float& ry) {
    if (finite(camPos) && finite(lookTarget)) {
        float dx = lookTarget.x - camPos.x;
        float dy = lookTarget.y - camPos.y;
        float len = std::sqrt(dx * dx + dy * dy);
        if (len > 0.05f) {
            fx = dx / len;
            fy = dy / len;
            rx = fy;
            ry = -fx;
            return;
        }
    }
    if (hasForward) {
        Vec3 fwd = A::GET_ENTITY_FORWARD_VECTOR(player);
        float len = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y);
        if (finite(fwd) && len > 0.001f) {
            fx = fwd.x / len;
            fy = fwd.y / len;
            rx = fy;
            ry = -fx;
            return;
        }
    }
    fx = 0.0f; fy = 1.0f; rx = 1.0f; ry = 0.0f;
}

bool is_owned_clone(Ref actor, Ref player) {
    return valid(actor) && !same(actor, player) && !same(actor, A::PLAYER_PED_ID()) && A::DOES_ENTITY_EXIST(actor);
}

Ref find_nearest_vehicle(Vec3 pos, float maxDist) {
    std::vector<Ref> vehs(256);
    int n = shvi::world_get_all(SHVI_ENTITY_VEHICLE, vehs.data(), static_cast<int>(vehs.size()));
    Ref best{};
    float bestD2 = maxDist * maxDist;
    for (int i = 0; i < n && i < static_cast<int>(vehs.size()); ++i) {
        if (!valid(vehs[i]) || !A::DOES_ENTITY_EXIST(vehs[i])) continue;
        Vec3 vp = A::GET_ENTITY_COORDS(vehs[i], true);
        if (!finite(vp)) continue;
        float d2 = dist_sq(pos, vp);
        if (d2 < bestD2) {
            bestD2 = d2;
            best = vehs[i];
        }
    }
    return best;
}

template <typename CanUse>
Ref find_nearest_skin_source(Vec3 pos, float maxDist, const CanUse& canUse) {
    const auto count = shvi::world_get_all(SHVI_ENTITY_PED, nullptr, 0);
    if (count <= 0) return {};
    std::vector<Ref> peds(static_cast<std::size_t>(count) + 16);
    const int read = shvi::world_get_all(SHVI_ENTITY_PED, peds.data(), static_cast<int>(peds.size()));
    Ref best{};
    float bestD2 = maxDist * maxDist;
    for (int i = 0; i < read && i < static_cast<int>(peds.size()); ++i) {
        const Ref ped = peds[i];
        if (!canUse(ped)) continue;
        const Vec3 position = A::GET_ENTITY_COORDS(ped, true);
        if (!finite(position)) continue;
        const float distance = dist_sq(pos, position);
        if (distance < bestD2) {
            bestD2 = distance;
            best = ped;
        }
    }
    return best;
}

// 4PlayersCoop v2.0.0 (vyksav), adapted for TwinPort on 2026-12-18.
constexpr std::uint32_t kPersCharJason = 0x072B3FF4u;
constexpr std::uint32_t kPersCharLucia = 0xD058819Fu;
constexpr std::uint64_t kModelJason = 0xFBF1DAE41545B75Dull;
constexpr std::uint64_t kModelLucia = 0x6B13B6B43F959856ull;

const char* protagonist_model_name(std::uint64_t model) {
    if (model == kModelJason) return "Jason";
    if (model == kModelLucia) return "Lucia";
    return "Default";
}

Vec3 spot_near_player(Ref player, bool hasForward, int cloneIdx);

bool start_spawn(std::unique_ptr<trainer::Trainer>& sample, Ref player,
                 std::size_t slot, bool hasForward, const char* tag,
                 std::uint64_t model, std::optional<Vec3> position) {
    const auto* api = shvi::api();
    if (!SHVI_API_HAS(api, native_call_succeeded) || !api->native_call_succeeded ||
        !api->script_object_pin || !api->script_object_unpin) {
        api->log("story_probe: co-op creation requires task pins and native dispatch status");
        return false;
    }
    sample = std::make_unique<trainer::Trainer>();
    sample->settings.showStatus = false;
    sample->settings.strictPedSpawn = true;
    // 4PlayersCoop v2.0.0 (vyksav), adapted for TwinPort on 2026-12-18.
    sample->settings.pedModelOverride = model;
    sample->settings.pedSpawnPosition = [slot, hasForward, position](Ref owner) {
        return position.value_or(spot_near_player(owner, hasForward, static_cast<int>(slot)));
    };
    sample->Refresh();
    sample->Tick();
    auto feat = sample->Find("spawn.clone");
    if (!feat || !sample->Activate(*feat)) {
        api->log("story_probe: spawn.clone unavailable");
        sample.reset();
        return false;
    }
    log_pos(tag, A::GET_ENTITY_COORDS(player, true));
    return true;
}

float normalize_stick(std::int16_t raw, std::int16_t deadzone) {
    float v = static_cast<float>(raw);
    float dz = static_cast<float>(deadzone);
    if (std::fabs(v) <= dz) return 0.0f;
    float sign = v > 0.0f ? 1.0f : -1.0f;
    float norm = (std::fabs(v) - dz) / (32767.0f - dz);
    return clampf(norm, 0.0f, 1.0f) * sign;
}

float normalize_u16_axis(std::uint32_t raw, float deadzone) {
    float v = (static_cast<float>(raw) - 32767.5f) / 32767.5f;
    if (std::fabs(v) <= deadzone) return 0.0f;
    float sign = v > 0.0f ? 1.0f : -1.0f;
    float norm = (std::fabs(v) - deadzone) / (1.0f - deadzone);
    return clampf(norm, 0.0f, 1.0f) * sign;
}

bool device_in_use(const std::vector<CloneSlot>& clones, InputDevice dev, int ignoreIdx = -1) {
    if (dev == InputDevice::None) return false;
    for (int i = 0; i < static_cast<int>(clones.size()); ++i) {
        if (i != ignoreIdx && clones[i].device == dev) return true;
    }
    return false;
}

bool is_device_available(InputDevice dev, const bool padConnected[4], const WinMmPadInfo winmm[kMaxWinMmPads]) {
    switch (dev) {
        case InputDevice::Pad0: return padConnected[0];
        case InputDevice::Pad1: return padConnected[1];
        case InputDevice::Pad2: return padConnected[2];
        case InputDevice::Pad3: return padConnected[3];
        case InputDevice::Joy0: return winmm[0].connected;
        case InputDevice::Joy1: return winmm[1].connected;
        case InputDevice::Joy2: return winmm[2].connected;
        case InputDevice::Joy3: return winmm[3].connected;
        case InputDevice::Keyboard:
        case InputDevice::None: return true;
        default: return false;
    }
}

bool is_remote_controller(InputDevice device, int remoteSlot) {
    return remoteSlot >= 0 && remoteSlot < static_cast<int>(kControllerSlots.size()) &&
        kControllerSlots[remoteSlot] == device;
}

int choose_remote_controller_slot(const bool connected[4], InputDevice protagonist) {
    for (int slot = 3; slot >= 1; --slot) {
        if (!connected[slot] && kControllerSlots[slot] != protagonist) return slot;
    }
    return -1;
}

InputDevice pick_default_device(const std::vector<CloneSlot>& clones, const bool padConnected[4],
                                const WinMmPadInfo winmm[kMaxWinMmPads], InputDevice primary,
                                const std::array<ClonePreferences, kMaxClones>& preferences,
                                InputDevice fallback = InputDevice::None) {
    constexpr InputDevice kPriority[] = {
        InputDevice::Pad0, InputDevice::Pad1, InputDevice::Pad2, InputDevice::Pad3,
        InputDevice::Joy0, InputDevice::Joy1, InputDevice::Joy2, InputDevice::Joy3,
        InputDevice::Keyboard
    };
    for (InputDevice dev : kPriority) {
        const bool reserved = std::any_of(preferences.begin(), preferences.end(), [dev](const ClonePreferences& preference) {
            return !preference.autoAssignDevice && preference.device == dev;
        });
        if (dev != primary && !reserved && is_device_available(dev, padConnected, winmm) && !device_in_use(clones, dev)) {
            return dev;
        }
    }
    return fallback;
}

// Drop-in: the clone slot a free controller takes when its player presses Start. A slot already
// set to that controller comes first; otherwise the first free slot on Automatic. kMaxClones = none.
std::size_t drop_in_slot(const std::array<ClonePreferences, kMaxClones>& preferences,
                         const std::array<bool, kMaxClones>& busy, InputDevice device) {
    for (std::size_t slot = 0; slot < kMaxClones; ++slot) {
        if (!preferences[slot].autoAssignDevice && preferences[slot].device == device) {
            return busy[slot] ? kMaxClones : slot;
        }
    }
    for (std::size_t slot = 0; slot < kMaxClones; ++slot) {
        if (!busy[slot] && preferences[slot].autoAssignDevice) return slot;
    }
    return kMaxClones;
}

InputDevice cycle_device_for_clone(const std::vector<CloneSlot>& clones, int idx,
                                   const bool padConnected[4], const WinMmPadInfo winmm[kMaxWinMmPads], InputDevice primary) {
    constexpr InputDevice kOrder[] = {
        InputDevice::Pad0, InputDevice::Pad1, InputDevice::Pad2, InputDevice::Pad3,
        InputDevice::Joy0, InputDevice::Joy1, InputDevice::Joy2, InputDevice::Joy3,
        InputDevice::Keyboard, InputDevice::None
    };
    constexpr int kCount = static_cast<int>(sizeof(kOrder) / sizeof(kOrder[0]));
    int cur = 0;
    for (int i = 0; i < kCount; ++i) {
        if (kOrder[i] == clones[idx].device) { cur = i; break; }
    }
    for (int step = 1; step <= kCount; ++step) {
        InputDevice cand = kOrder[(cur + step) % kCount];
        if (cand != primary && is_device_available(cand, padConnected, winmm) && !device_in_use(clones, cand, idx)) {
            return cand;
        }
    }
    return clones[idx].device;
}

CloneInput read_device_input(InputDevice dev, const XInputState padStates[4], const bool padConnected[4],
                             const WinMmPadInfo winmm[kMaxWinMmPads],
                             bool prevJump[static_cast<int>(InputDevice::Count)],
                             bool prevVehToggle[static_cast<int>(InputDevice::Count)],
                             bool prevWeaponCycle[static_cast<int>(InputDevice::Count)],
                             bool prevInteract[static_cast<int>(InputDevice::Count)] = nullptr) {
    CloneInput in{};
    int dIdx = static_cast<int>(dev);
    bool jumpDown = false;
    bool vehDown = false;
    bool wpnDown = false;
    bool interactDown = false;
    bool reloadDown = false;
    static bool prevReload[static_cast<int>(InputDevice::Count)]{};

    if (dev == InputDevice::Keyboard) {
        bool w = key_down(kVkW);
        bool s = key_down(kVkS);
        bool a = key_down(kVkA);
        bool d = key_down(kVkD);
        bool sp = key_down(kVkSpace);
        bool sh = key_down(kVkLShift);
        bool al = key_down(kVkLAlt);
        bool ctrl = key_down(kVkCtrl);
        in.moveFwd    = (w ? 1.0f : 0.0f) - (s ? 1.0f : 0.0f);
        in.moveRight  = (d ? 1.0f : 0.0f) - (a ? 1.0f : 0.0f);
        in.throttle   = w ? 1.0f : 0.0f;
        in.brake      = s ? 1.0f : 0.0f;
        in.steer      = in.moveRight;
        in.walk       = al;
        in.sprint     = sh;
        in.aim        = !ctrl && (key_down(kVkRButton) || key_down(kVkC));
        in.fire       = !ctrl && (key_down(kVkLButton) || key_down(kVkG));
        in.accel      = w;
        in.reverse    = s;
        in.steerLeft  = a;
        in.steerRight = d;
        in.handbrake  = sp;
        in.boost      = sh;
        jumpDown      = sp;
        vehDown       = !ctrl && key_down(kVkF);
        wpnDown       = !ctrl && key_down(kVkTab);
        interactDown  = !ctrl && key_down('E');
        reloadDown    = !ctrl && key_down('R');
    } else if (dev == InputDevice::Pad0 || dev == InputDevice::Pad1 ||
               dev == InputDevice::Pad2 || dev == InputDevice::Pad3) {
        const int slot = dev == InputDevice::Pad0 ? 0 : dIdx - 1;
        if (padConnected[slot]) {
            const auto& gp = padStates[slot].Gamepad;
            float lx = normalize_stick(gp.sThumbLX, kXInputLeftDeadzone);
            float ly = normalize_stick(gp.sThumbLY, kXInputLeftDeadzone);
            float rx = normalize_stick(gp.sThumbRX, kXInputRightDeadzone);
            float ry = normalize_stick(gp.sThumbRY, kXInputRightDeadzone);
            in.moveRight  = lx;
            in.moveFwd    = ly;
            in.aimRight   = rx;
            in.aimUp      = ry;
            in.throttle   = static_cast<float>(gp.bRightTrigger) / 255.0f;
            in.brake      = static_cast<float>(gp.bLeftTrigger) / 255.0f;
            in.steer      = lx;
            in.sprint     = (gp.wButtons & (kXInputA | kXInputLeftThumb)) != 0;
            in.aim        = gp.bLeftTrigger > 80;
            in.fire       = gp.bRightTrigger > 120;
            in.accel      = gp.bRightTrigger > kXInputTriggerThresh;
            in.reverse    = gp.bLeftTrigger > kXInputTriggerThresh;
            in.steerLeft  = lx < -0.25f;
            in.steerRight = lx > 0.25f;
            in.handbrake  = (gp.wButtons & (kXInputA | kXInputRightShoulder)) != 0;
            in.driverAimHeld = (gp.wButtons & kXInputLeftShoulder) != 0;
            in.lookBehindHeld = (gp.wButtons & kXInputRightThumb) != 0;
            in.pad = static_cast<std::uint16_t>(gp.wButtons & 0x000F);
            in.driverFireHeld = (gp.wButtons & (kXInputRightShoulder | kXInputB)) != 0;
            in.driverBrakeHeld = (gp.wButtons & kXInputA) != 0;
            in.boost      = gp.bRightTrigger > 225 && !in.handbrake;
            jumpDown      = (gp.wButtons & kXInputX) != 0;
            vehDown       = (gp.wButtons & kXInputY) != 0;
            wpnDown       = (gp.wButtons & kXInputLeftShoulder) != 0;
            interactDown  = (gp.wButtons & kXInputB) != 0;
            reloadDown    = (gp.wButtons & kXInputRightShoulder) != 0;  // handbrake in a vehicle, reload on foot
        }
    } else if (dev == InputDevice::Joy0 || dev == InputDevice::Joy1 ||
               dev == InputDevice::Joy2 || dev == InputDevice::Joy3) {
        int j = dIdx - static_cast<int>(InputDevice::Joy0);
        if (winmm[j].connected) {
            const auto& ji = winmm[j].state;
            float lx = normalize_u16_axis(ji.dwXpos, 0.22f);
            float ly = -normalize_u16_axis(ji.dwYpos, 0.22f);
            float rx = normalize_u16_axis(ji.dwZpos, 0.22f);
            float ry = -normalize_u16_axis(ji.dwRpos, 0.22f);
            std::uint32_t b = ji.dwButtons;
            // Sony DS4/DualSense HID mapping: bit0=Square, bit1=Cross, bit3=Triangle, bit4=L1, bit5=R1, bit6=L2, bit7=R2, bit10=L3
            in.moveRight  = lx;
            in.moveFwd    = ly;
            in.aimRight   = rx;
            in.aimUp      = ry;
            in.throttle   = (b & (1u << 7)) ? 1.0f : 0.0f;
            in.brake      = (b & (1u << 6)) ? 1.0f : 0.0f;
            in.steer      = lx;
            in.sprint     = (b & ((1u << 1) | (1u << 10))) != 0;
            in.aim        = (b & (1u << 6)) != 0;
            in.fire       = (b & (1u << 7)) != 0;
            in.accel      = (b & (1u << 7)) != 0;
            in.reverse    = (b & (1u << 6)) != 0;
            in.steerLeft  = lx < -0.25f;
            in.steerRight = lx > 0.25f;
            in.handbrake  = (b & ((1u << 1) | (1u << 5))) != 0;
            in.driverAimHeld = (b & (1u << 4)) != 0;
            in.driverFireHeld = (b & ((1u << 5) | (1u << 2))) != 0;
            in.driverBrakeHeld = (b & (1u << 1)) != 0;
            in.boost      = in.accel && ((b & (1u << 5)) != 0);
            jumpDown      = (b & 1u) != 0;
            vehDown       = (b & (1u << 3)) != 0;
            wpnDown       = (b & (1u << 4)) != 0;
            interactDown  = (b & (1u << 2)) != 0;
            reloadDown    = (b & (1u << 5)) != 0;
        }
    }

    in.jumpPressed        = jumpDown && !prevJump[dIdx];
    in.vehTogglePressed   = vehDown && !prevVehToggle[dIdx];
    in.weaponCycleHeld    = wpnDown;
    in.weaponCyclePressed = wpnDown && !prevWeaponCycle[dIdx];
    if (prevInteract) {
        in.interactPressed = interactDown && !prevInteract[dIdx];
        prevInteract[dIdx] = interactDown;
    } else {
        in.interactPressed = interactDown;
    }
    prevJump[dIdx]        = jumpDown;
    prevVehToggle[dIdx]   = vehDown;
    prevWeaponCycle[dIdx] = wpnDown;
    in.reloadPressed      = reloadDown && !prevReload[dIdx];
    prevReload[dIdx]      = reloadDown;
    return in;
}

std::uint32_t joaat(const char* s) {
    std::uint32_t h = 0;
    while (s && *s) {
        char c = *s++;
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        h += static_cast<std::uint8_t>(c);
        h += (h << 10);
        h ^= (h >> 6);
    }
    h += (h << 3);
    h ^= (h >> 11);
    h += (h << 15);
    return h;
}

// Teammate blips on the map and minimap. GTA VI blips are RDR2-style (a style hash first); the recipe,
// the attach hash and the removal by pointer come from Kerosene (MIT, ACDevkit), tested there in game.
struct TeamBlip {
    std::int32_t id = 0;
    Ref owner{};
    bool pinned = false;
};

void remove_team_blip(TeamBlip& b) {
    if (b.id && A::DOES_BLIP_EXIST(b.id)) {
        alignas(16) std::uint64_t cell[2] = {static_cast<std::uint32_t>(b.id), 0};  // a bare id would be read as an address
        A::REMOVE_BLIP(shvi_p2u(cell));
    }
    b = {};
}

void update_team_blip(TeamBlip& b, Ref owner, const char* style) {
    if (b.id && (!same(b.owner, owner) || !A::DOES_BLIP_EXIST(b.id))) remove_team_blip(b);
    const Vec3 pos = A::GET_ENTITY_COORDS(owner, true);
    if (!finite(pos)) return;
    if (b.id) {
        if (!b.pinned) A::SET_BLIP_COORDS(b.id, pos);
        return;
    }
    const auto make = [&] {
        b.id = A::BLIP_ADD_FOR_COORDS(joaat(style), pos);  // made where the player is, so it never shows elsewhere
        if (b.id) A::SET_BLIP_SPRITE(b.id, joaat("blip_npc"), false);
    };
    make();
    if (!b.id) return;
    b.owner = owner;
    const std::int32_t got = shvi::nativedb::_UNNAMED::_0x62918CED7CBC0752(b.id, owner, static_cast<std::int32_t>(0x48C76438u), 0, true);
    if (got != 0 && got != -1) b.id = got;
    b.pinned = A::DOES_BLIP_EXIST(b.id);
    if (!b.pinned) make();  // the failed pin took the blip with it: a point blip moved every update
}

struct CloneWeaponEntry {
    std::uint32_t hash;
    const char* name;
};

// Verified GTA VI WEAPONSPEC_*_DEFAULT hashes from nativedb/db/1794606036/names/weapons.tsv
constexpr CloneWeaponEntry kKnownCloneWeapons[] = {
    {0x5875B5DCu, "Klose K17 (Pistol)"},
    {0x362C337Eu, "Girardi ES9 (Pistol)"},
    {0x63701876u, "Duke 1922 (Pistol)"},
    {0x29EB8AE0u, "Kalinga .50 (Pistol)"},
    {0xA0F6D6A7u, "Nipper .38 (Pistol)"},
    {0x63900E61u, "Mustang .357 (Revolver)"},
    {0x9B877501u, "Vom Feuer VF5 (SMG)"},
    {0x78F78BADu, "AdB PD-90 (SMG)"},
    {0x241C85A2u, "Wortham W-10 (Micro SMG)"},
    {0xF238661Cu, "Moreland 850 (Shotgun)"},
    {0xA4C51AAEu, "Super400 (Combat Shotgun)"},
    {0x62315124u, "KVGA-12 (Auto Shotgun)"},
    {0x298D4E30u, "Duke 556 (Carbine)"},
    {0x5DD5E66Du, "Kozlov KZ-59 (Assault Rifle)"},
    {0xD20C3144u, "AdB FRA (Battle Rifle)"},
    {0xD1882243u, "AdB M350 (LMG)"},
    {0x13A8DC79u, "Laird 350 (Sniper)"},
    {0xED6E6008u, "Machete"},
};

// Verified GTA VI script-used armed loadouts from nativedb/db/1794606036/names/loadouts.tsv
struct CloneLoadoutEntry {
    std::uint32_t loadoutHash;
    std::uint32_t fallbackWeaponHash;
    const char* name;
};

constexpr CloneLoadoutEntry kCloneLoadouts[] = {
    {0x0541F4BDu, 0x298D4E30u, "Jason Loadout (Rifle + Pistol)"}, // LO_BIL_FINAL_JASON
    {0xC9EF4BC7u, 0x5875B5DCu, "Suppressed Pistol (Jason)"},       // LO_AIR_FINAL_JASON_PISTOL_SUPPRESSED
    {0x80F1D872u, 0x362C337Eu, "Pistol (Paradox)"},                // LO_AG_TSS_PARADOX_PISTOL
    {0xA0C88F2Du, 0x63900E61u, "Magnum Revolver"},                 // LO_AIR_FINAL_KORDELL_MAGNUM
    {0xC0F8999Au, 0x9B877501u, "SMG (Domini)"},                    // LO_AG_TSS_DOMINI_SMG
    {0x301C9F50u, 0xA4C51AAEu, "Combat Shotgun"},                  // LO_AG_TSS_COMBAT_SHOTGUN
    {0x652D94E1u, 0xF238661Cu, "SWAT Shotgun"},                    // LO_BAN_FINAL_SWAT_SHOTGUN
    {0x93FDDD81u, 0x298D4E30u, "SWAT Rifle"},                      // LO_BAN_FINAL_SWAT_RIFLE
    {0xB3D00361u, 0x5DD5E66Du, "Assault Rifle (Lucia)"},           // LO_AIR_FINAL_LUCIA_RIFLE
    {0x2D58B65Eu, 0xD1882243u, "Heavy Weapon (Kordell)"},          // LO_AIR_FINAL_KORDELL_HEAVY
    {0x859497C4u, 0xED6E6008u, "Machete (Melee)"},                 // LO_AG_TSS_MACHETE
};

struct GamepadMenuEvents {
    bool toggleMenu = false;
    bool up = false;
    bool down = false;
    bool left = false;
    bool right = false;
    bool select = false;
    bool back = false;
};

struct GamepadMenuPoller {
    bool prevToggle = false;
    bool prevUp = false;
    bool prevDown = false;
    bool prevLeft = false;
    bool prevRight = false;
    bool prevSelect = false;
    bool prevBack = false;
    std::uint64_t upRepeatAt = 0;
    std::uint64_t downRepeatAt = 0;

    void reset_edges() {
        prevToggle = prevUp = prevDown = prevLeft = prevRight = prevSelect = prevBack = true;
        upRepeatAt = downRepeatAt = 0;
    }

    GamepadMenuEvents poll(const XInputState padStates[4], const bool padConnected[4],
                           const WinMmPadInfo winmm[kMaxWinMmPads], std::uint64_t now,
                           bool dpadOnlyNav = false) {
        bool toggle = false, up = false, down = false, left = false, right = false, select = false, back = false;
        for (int s = 0; s < 4; ++s) {
            if (!padConnected[s]) continue;
            const auto& gp = padStates[s].Gamepad;
            const std::uint16_t b = gp.wButtons;
            const float lx = normalize_stick(gp.sThumbLX, kXInputLeftDeadzone);
            const float ly = normalize_stick(gp.sThumbLY, kXInputLeftDeadzone);
            // RB + D-Pad Right (0.4.0): L3+R3 shows the stamina gauge, RB + D-Pad Left belongs to Kerosene.
            toggle |= ((b & kXInputRightShoulder) != 0) && ((b & kXInputDpadRight) != 0);
            up     |= ((b & kXInputDpadUp) != 0) || (!dpadOnlyNav && ly > 0.55f);
            down   |= ((b & kXInputDpadDown) != 0) || (!dpadOnlyNav && ly < -0.55f);
            left   |= ((b & kXInputDpadLeft) != 0) || ((b & kXInputLeftShoulder) != 0) || (!dpadOnlyNav && lx < -0.55f);
            right  |= ((b & kXInputDpadRight) != 0) || ((b & kXInputRightShoulder) != 0) || (!dpadOnlyNav && lx > 0.55f);
            select |= (b & kXInputA) != 0;
            back   |= (b & kXInputB) != 0;
        }
        for (int j = 0; j < kMaxWinMmPads; ++j) {
            if (!winmm[j].connected) continue;
            const auto& ji = winmm[j].state;
            const std::uint32_t b = ji.dwButtons;
            const float lx = normalize_u16_axis(ji.dwXpos, 0.22f);
            const float ly = -normalize_u16_axis(ji.dwYpos, 0.22f);
            const std::uint32_t pov = ji.dwPOV;
            const bool povActive = pov != 0xFFFFu && pov != 65535u;
            const bool povUp    = povActive && (pov >= 31500 || pov <= 4500);
            const bool povRight = povActive && (pov >= 4500 && pov <= 13500);
            const bool povDown  = povActive && (pov >= 13500 && pov <= 22500);
            const bool povLeft  = povActive && (pov >= 22500 && pov <= 31500);
            // DS4/DualSense: bit1=Cross, bit2=Circle, bit4=L1, bit5=R1, bit10=L3, bit11=R3
            toggle |= ((b & (1u << 5)) != 0) && povRight;
            up     |= povUp || (!dpadOnlyNav && ly > 0.55f);
            down   |= povDown || (!dpadOnlyNav && ly < -0.55f);
            left   |= povLeft || ((b & (1u << 4)) != 0) || (!dpadOnlyNav && lx < -0.55f);
            right  |= povRight || ((b & (1u << 5)) != 0) || (!dpadOnlyNav && lx > 0.55f);
            select |= (b & (1u << 1)) != 0;
            back   |= (b & (1u << 2)) != 0;
        }

        GamepadMenuEvents ev{};
        ev.toggleMenu = toggle && !prevToggle;
        if (up) {
            if (!prevUp) { ev.up = true; upRepeatAt = now + 320; }
            else if (now >= upRepeatAt) { ev.up = true; upRepeatAt = now + 130; }
        } else {
            upRepeatAt = 0;
        }
        if (down) {
            if (!prevDown) { ev.down = true; downRepeatAt = now + 320; }
            else if (now >= downRepeatAt) { ev.down = true; downRepeatAt = now + 130; }
        } else {
            downRepeatAt = 0;
        }
        ev.left   = left && !prevLeft;
        ev.right  = right && !prevRight;
        ev.select = select && !prevSelect;
        ev.back   = back && !prevBack;

        prevToggle = toggle;
        prevUp     = up;
        prevDown   = down;
        prevLeft   = left;
        prevRight  = right;
        prevSelect = select;
        prevBack   = back;
        return ev;
    }
};

bool keyboard_gameplay_active() {
    // GetAsyncKeyState sees the whole desktop: a click in another window must not switch player 1 to the keyboard.
    unsigned long foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    if (foreground != GetCurrentProcessId()) return false;
    if (key_down(kVkCtrl)) return false;
    return key_down(kVkW) || key_down(kVkA) || key_down(kVkS) || key_down(kVkD) ||
           key_down(kVkSpace) || key_down(kVkLShift) || key_down(kVkF) ||
           key_down(kVkLButton) || key_down(kVkRButton) || key_down(kVkTab) ||
           key_down('E') || key_down('R');
}

// Any button, trigger or stick past its dead zone on a connected pad (the image bench waits for none).
bool pad_touched(const XInputState padStates[4], const bool padConnected[4]) {
    for (int s = 0; s < 4; ++s) {
        const auto& g = padStates[s].Gamepad;
        if (padConnected[s] && (g.wButtons || g.bLeftTrigger > 40 || g.bRightTrigger > 40 || std::abs(g.sThumbLX) > 9000 ||
                                std::abs(g.sThumbLY) > 9000 || std::abs(g.sThumbRX) > 9000 || std::abs(g.sThumbRY) > 9000))
            return true;
    }
    return false;
}

bool pad_gameplay_active(InputDevice dev, const XInputState padStates[4], const bool padConnected[4]) {
    if (dev != InputDevice::Pad0 && dev != InputDevice::Pad1 &&
        dev != InputDevice::Pad2 && dev != InputDevice::Pad3) return false;
    const int slot = dev == InputDevice::Pad0 ? 0 : static_cast<int>(dev) - 1;
    if (!padConnected[slot]) return false;
    const auto& gp = padStates[slot].Gamepad;
    return gp.wButtons != 0 || gp.bLeftTrigger > 35 || gp.bRightTrigger > 35 ||
           std::abs(gp.sThumbLX) > kXInputLeftDeadzone || std::abs(gp.sThumbLY) > kXInputLeftDeadzone ||
           std::abs(gp.sThumbRX) > kXInputRightDeadzone || std::abs(gp.sThumbRY) > kXInputRightDeadzone;
}

// Additional verified weapon hashes observed in GTA VI scripts (trainer_data.inc)
constexpr std::uint32_t kExtraKnownWeaponHashes[] = {
    0x5595784Fu, 0x9C7767FEu, 0x9F8BDBF9u, 0x9B877501u, 0x298D4E30u,
    0xEBA4BBDEu, 0xD17E2826u, 0x74FBF8D2u, 0x0555971Du, 0xF238661Cu,
    0x5AAE9333u, 0x13A8DC79u, 0x25EAE03Cu, 0x59AF43D5u, 0xF591E1D5u,
};

// Bare hands. The game does not know them as WEAPON_UNARMED, so nothing was ever put away: it is asked (run()).
std::uint32_t g_bareHands = 0;
std::uint32_t bare_hands() { return g_bareHands ? g_bareHands : joaat("WEAPON_UNARMED"); }

const char* weapon_display_name(std::uint32_t hash) {
    const std::uint32_t unarmed = joaat("WEAPON_UNARMED");
    if (hash == 0 || hash == unarmed || hash == bare_hands()) return "Unarmed";
    for (const auto& entry : kKnownCloneWeapons) {
        if (entry.hash == hash) return entry.name;
    }
    for (const auto& lo : kCloneLoadouts) {
        if (lo.loadoutHash == hash) return lo.name;
    }
    if (const auto* known = coop_inventory::find(hash)) return known->name;
    return "Weapon";
}

bool is_firearm_weapon(std::uint32_t hash) {
    const std::uint32_t unarmed = joaat("WEAPON_UNARMED");
    return hash != 0 && hash != unarmed && hash != bare_hands();
}

std::uint32_t clone_current_weapon(Ref ped, bool hasGetCurWpn, bool hasHeldWpn = false) {
    if (!valid(ped)) return 0;
    if (hasGetCurWpn) {
        std::uint32_t w = 0;
        if (A::GET_CURRENT_PED_WEAPON(ped, shvi_p2u(&w), 0, false) && is_firearm_weapon(w)) return w;
    }
    if (hasHeldWpn) {
        const std::uint32_t h = A::_GET_PED_CURRENT_HELD_WEAPON(ped);
        if (is_firearm_weapon(h)) return h;
    }
    return 0;
}

std::uint32_t clone_effective_weapon(const CloneSlot& c, bool hasGetCurWpn, bool hasHeldWpn = false) {
    if (c.away) return 0;
    if (c.weaponIdx >= 0 && is_firearm_weapon(c.lastEquippedWeapon)) return c.lastEquippedWeapon;
    const std::uint32_t cur = clone_current_weapon(c.actor, hasGetCurWpn, hasHeldWpn);
    if (is_firearm_weapon(cur)) return cur;
    return 0;
}

void push_unique_weapon(std::vector<std::uint32_t>& list, std::uint32_t hash) {
    if (!is_firearm_weapon(hash)) return;
    if (std::find(list.begin(), list.end(), hash) == list.end()) {
        list.push_back(hash);
    }
}

std::vector<std::uint32_t> collect_ped_weapons(Ref ped, bool hasHasWeapon, bool hasGetCurWpn,
                                               bool hasBestWpn, bool hasHeldWpn = false) {
    std::vector<std::uint32_t> weapons;
    if (!valid(ped) || !A::DOES_ENTITY_EXIST(ped)) return weapons;
    push_unique_weapon(weapons, clone_current_weapon(ped, hasGetCurWpn, hasHeldWpn));
    if (hasBestWpn) {
        push_unique_weapon(weapons, A::GET_BEST_PED_WEAPON(ped, false, true));
    }
    if (hasHasWeapon) {
        for (const auto& entry : kKnownCloneWeapons) {
            if (A::HAS_PED_GOT_WEAPON(ped, entry.hash, 0, false)) {
                push_unique_weapon(weapons, entry.hash);
            }
        }
        for (const std::uint32_t hash : kExtraKnownWeaponHashes) {
            if (A::HAS_PED_GOT_WEAPON(ped, hash, 0, false)) {
                push_unique_weapon(weapons, hash);
            }
        }
    }
    return weapons;
}

// What the player lets go of the wheel on: a weapon (or the bare hands), or a first aid kit.
struct WheelChoice {
    bool made = false;
    std::uint32_t weapon = 0;
};

WheelChoice update_weapon_wheel(CloneSlot& c, CloneInput& in, InputDevice device, std::uint64_t now,
                                const coop_inventory::Bag& bag) {
    auto& wheel = c.weaponWheel;
    WheelChoice choice;
    if (wheel.device != device || now - wheel.sampledAt > WeaponWheel::kMaxSampleGapMs) {
        wheel = {};
    }
    wheel.device = device;
    wheel.sampledAt = now;
    in.weaponCyclePressed = false;
    const bool wasOpen = wheel.open;
    if (!in.weaponCycleHeld) {
        // A short tap keeps the regular cycle. An interrupted or unselected hold does nothing.
        in.weaponCyclePressed = wheel.pressedAt && !wasOpen && now - wheel.pressedAt < WeaponWheel::kHoldMs;
        if (wasOpen && wheel.selected()) choice = {true, wheel.selected()};
        wheel = {};
        wheel.device = device;
        wheel.sampledAt = now;
        wheel.ready = true;
    } else if (wheel.ready) {
        if (!wheel.pressedAt) wheel.pressedAt = now;
        if (now - wheel.pressedAt >= WeaponWheel::kHoldMs) {
            if (!wasOpen) {
                wheel.open = true;
                using coop_inventory::Kind;
                wheel.weapons[static_cast<std::size_t>(Kind::Melee)].push_back(joaat("WEAPON_UNARMED"));
                for (const auto& e : bag.weapons) {
                    const auto* known = coop_inventory::find(e.weapon);
                    if (!known) continue;
                    auto& list = wheel.weapons[static_cast<std::size_t>(known->kind)];
                    if (e.weapon == bag.held) {
                        wheel.shown[static_cast<std::size_t>(known->kind)] = static_cast<int>(list.size());
                        wheel.slot = static_cast<int>(known->kind);
                    }
                    list.push_back(e.weapon);
                }
                if (bag.firstAid > 0) wheel.weapons[static_cast<std::size_t>(Kind::Item)].push_back(kFirstAidItem);
            }
            if (std::hypot(in.aimRight, in.aimUp) >= 0.60f) wheel.slot = coop_wheel::slot_at(in.aimRight, in.aimUp);
            // RB / R1: the next weapon of that kind.
            if (in.reloadPressed && wheel.slot >= 0 && !wheel.weapons[wheel.slot].empty())
                wheel.shown[wheel.slot] = (wheel.shown[wheel.slot] + 1) % static_cast<int>(wheel.weapons[wheel.slot].size());
        }
    }
    if (wasOpen || wheel.open) {
        in.aimRight = in.aimUp = 0;
        in.aim = in.fire = in.reloadPressed = false;
    }
    return choice;
}

std::string upper_ascii(std::string text) {
    for (char& ch : text)
        if (ch >= 'a' && ch <= 'z') ch -= 32;
    return text;
}

// `clip`: the rounds in the magazine of the weapon in hand, -1 unknown.
std::vector<coop_wheel::Slot> wheel_slots(const WeaponWheel& wheel, const coop_inventory::Bag& bag, bool unlimited, int clip = -1) {
    std::vector<coop_wheel::Slot> slots(coop_wheel::kSlots);
    for (std::size_t i = 0; i < slots.size(); ++i) {
        const auto& list = wheel.weapons[i];
        auto& slot = slots[i];
        slot.filled = !list.empty();
        slot.count = static_cast<int>(list.size());
        slot.index = wheel.shown[i];
        if (list.empty()) continue;
        const std::uint32_t weapon = list[static_cast<std::size_t>(wheel.shown[i])];
        if (weapon == kFirstAidItem) {
            slot.name = tr("wheel.first_aid", "First aid kit");
            slot.clip = std::to_string(bag.firstAid);
        } else if (weapon == joaat("WEAPON_UNARMED")) {
            slot.name = tr("weapon.unarmed", "Unarmed");
            slot.fist = true;
            slot.inHand = !bag.held;
        } else {
            slot.name = weapon_display_name(weapon);
            slot.inHand = weapon == bag.held;
            const auto* known = coop_inventory::find(weapon);
            for (const auto& e : bag.weapons) {
                if (e.weapon != weapon || !known || known->kind == coop_inventory::Kind::Melee) continue;
                if (unlimited) slot.clip = tr("menu.rules.ammo_unlimited", "Unlimited");
                else if (slot.inHand && clip >= 0) {
                    slot.clip = std::to_string(std::min(clip, e.ammo));
                    slot.reserve = std::to_string(std::max(0, e.ammo - clip));
                } else slot.clip = std::to_string(e.ammo);
            }
        }
        slot.name = upper_ascii(slot.name);
    }
    return slots;
}

void grant_ammo_to_ped(Ref ped, std::uint32_t weaponHash, bool hasSetAmmoByType, bool hasRecAmmo, bool hasRefill) {
    if (!valid(ped) || !A::DOES_ENTITY_EXIST(ped)) return;
    if (hasSetAmmoByType && hasRecAmmo && is_firearm_weapon(weaponHash)) {
        const std::uint32_t ammoType = A::_GET_AMMO_RECOMMENDED_TYPE_FOR_WEAPON(weaponHash);
        if (ammoType != 0) A::SET_PED_AMMO_BY_TYPE(ped, ammoType, 250, 0);
    }
    if (hasRefill) A::_REFILL_AMMO_IN_CURRENT_PED_WEAPON(ped);
}

void arm_clone(CloneSlot& c, bool hasGiveCollection, std::uint32_t loadoutHash = 0x0541F4BDu) {
    if (!valid(c.actor) || !A::DOES_ENTITY_EXIST(c.actor)) return;
    if (hasGiveCollection) {
        // Apply a verified armed loadout from GTA VI scripts (e.g. LO_BIL_FINAL_JASON).
        A::_GIVE_WEAPON_COLLECTION_TO_PED(c.actor, loadoutHash, 0x066532DDu);
    }
    c.armed = true;
}

std::uint32_t loadout_for_weapon_group(std::uint32_t weaponHash, bool hasWpnGroup) {
    if (hasWpnGroup && is_firearm_weapon(weaponHash)) {
        const std::uint32_t grp = A::GET_WEAPONTYPE_GROUP(weaponHash);
        if (grp == joaat("GROUP_PISTOL")) return 0xC9EF4BC7u;  // LO_AIR_FINAL_JASON_PISTOL_SUPPRESSED
        if (grp == joaat("GROUP_SMG"))    return 0xC0F8999Au;  // LO_AG_TSS_DOMINI_SMG
        if (grp == joaat("GROUP_SHOTGUN"))return 0x301C9F50u;  // LO_AG_TSS_COMBAT_SHOTGUN
        if (grp == joaat("GROUP_RIFLE"))  return 0x93FDDD81u;  // LO_BAN_FINAL_SWAT_RIFLE
        if (grp == joaat("GROUP_MG"))     return 0x2D58B65Eu;  // LO_AIR_FINAL_KORDELL_HEAVY
        if (grp == joaat("GROUP_MELEE"))  return 0x859497C4u;  // LO_AG_TSS_MACHETE
    }
    return 0x0541F4BDu; // LO_BIL_FINAL_JASON
}

void set_clone_weapon(CloneSlot& c, std::size_t cloneNumber, std::uint32_t selectedHash, std::uint64_t now,
                      bool hasGiveCollection, bool hasSetWeapon, bool hasBestWpn,
                      bool hasSetAmmoByType, bool hasRecAmmo, bool hasRefill) {
    if (!valid(c.actor)) return;
    if (!is_firearm_weapon(selectedHash) || selectedHash == 0xAFEF2A99u) {
        c.weaponIdx = -1;
        c.lastEquippedWeapon = 0;
        c.pendingEquipWeapon = 0;
        c.pendingEquipUntilMs = 0;
        if (hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, bare_hands(), true, 0, false, false, 4);
        char msg[96];
        std::snprintf(msg, sizeof(msg), "Clone %zu: Unarmed", cloneNumber);
        set_status(msg);
        return;
    }

    // If the selection is one of our verified GTA VI armed loadouts, grant that collection to the ped!
    std::uint32_t fallbackWpn = selectedHash;
    bool grantsLoadout = false;
    const char* label = weapon_display_name(selectedHash);
    for (const auto& lo : kCloneLoadouts) {
        if (lo.loadoutHash == selectedHash) {
            arm_clone(c, hasGiveCollection, lo.loadoutHash);
            grantsLoadout = true;
            fallbackWpn = lo.fallbackWeaponHash;
            label = lo.name;
            break;
        }
    }
    push_unique_weapon(c.extraWeapons, fallbackWpn);
    c.weaponIdx = 0;
    c.lastEquippedWeapon = fallbackWpn;
    c.pendingEquipWeapon = fallbackWpn;
    c.pendingEquipUntilMs = now + 6000; // Wait up to 6s for async loadout streaming and auto-equip best weapon
    const std::uint32_t immediateWpn = hasBestWpn ? A::GET_BEST_PED_WEAPON(c.actor, false, true) : 0;
    const std::uint32_t equipNow = is_firearm_weapon(immediateWpn) ? immediateWpn : fallbackWpn;
    if (hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, equipNow, true, 0, false, false, 4);
    if (grantsLoadout) grant_ammo_to_ped(c.actor, equipNow, hasSetAmmoByType, hasRecAmmo, hasRefill);
    char msg[96];
    std::snprintf(msg, sizeof(msg), "Clone %zu: %s", cloneNumber, label);
    set_status(msg);
}

std::vector<coop_menu::WeaponChoice> build_clone_weapon_choices(const CloneSlot&, Ref,
                                                                bool, bool, bool, bool) {
    std::vector<coop_menu::WeaponChoice> choices;
    choices.push_back({joaat("WEAPON_UNARMED"), twinport_i18n::tr("weapon.unarmed", "Unarmed")});
    for (const auto& lo : kCloneLoadouts) {
        choices.push_back({lo.loadoutHash, lo.name});
    }
    return choices;
}

int copy_weapons_from_protagonist(Ref player, CloneSlot& c, std::uint64_t now,
                                  bool hasGiveCollection, bool hasHasWeapon, bool hasSetWeapon,
                                  bool hasGetCurWpn, bool hasBestWpn, bool hasHeldWpn, bool hasWpnGroup,
                                  bool hasSetAmmoByType, bool hasRecAmmo, bool hasRefill) {
    if (!valid(player) || !valid(c.actor) || !A::DOES_ENTITY_EXIST(c.actor)) return 0;
    const auto protWeapons = collect_ped_weapons(player, hasHasWeapon, hasGetCurWpn, hasBestWpn, hasHeldWpn);
    const std::uint32_t primaryWpn = !protWeapons.empty() ? protWeapons.front() : 0x5875B5DCu;
    const std::uint32_t matchingLoadout = loadout_for_weapon_group(primaryWpn, hasWpnGroup);
    arm_clone(c, hasGiveCollection, matchingLoadout);

    for (const std::uint32_t hash : protWeapons) {
        push_unique_weapon(c.extraWeapons, hash);
    }
    push_unique_weapon(c.extraWeapons, primaryWpn);
    c.lastEquippedWeapon = primaryWpn;
    c.pendingEquipWeapon = primaryWpn;
    c.pendingEquipUntilMs = now + 6000;
    if (c.weaponIdx < 0) c.weaponIdx = 0;
    if (hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, primaryWpn, true, 0, false, false, 4);
    grant_ammo_to_ped(c.actor, primaryWpn, hasSetAmmoByType, hasRecAmmo, hasRefill);
    return static_cast<int>(protWeapons.size());
}

void cycle_clone_weapon(CloneSlot& c, std::size_t cloneNumber, bool hasGiveCollection,
                        bool hasHasWeapon, bool hasSetWeapon, bool hasGetCurWpn,
                        bool hasBestWpn, bool hasHeldWpn) {
    if (!valid(c.actor)) return;
    if (!c.armed) arm_clone(c, hasGiveCollection);

    // Prefer weapons the ped ACTUALLY owns in GTA VI's inventory so every L1/LB/Tab press visibly switches!
    std::vector<std::uint32_t> owned = collect_ped_weapons(c.actor, hasHasWeapon, hasGetCurWpn, hasBestWpn, hasHeldWpn);
    if (owned.empty()) {
        for (const std::uint32_t hash : c.extraWeapons) push_unique_weapon(owned, hash);
    }

    const std::uint32_t cur = clone_current_weapon(c.actor, hasGetCurWpn, hasHeldWpn);
    if (owned.empty()) {
        if (is_firearm_weapon(cur)) {
            c.lastEquippedWeapon = cur;
            c.weaponIdx = -1;
            if (hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, bare_hands(), true, 0, false, false, 4);
            char msg[96];
            std::snprintf(msg, sizeof(msg), "Clone %zu: Unarmed", cloneNumber);
            set_status(msg);
        } else if (is_firearm_weapon(c.lastEquippedWeapon)) {
            c.weaponIdx = 0;
            c.away = false;
            if (hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, c.lastEquippedWeapon, true, 0, false, false, 4);
            char msg[96];
            std::snprintf(msg, sizeof(msg), "Clone %zu: %s", cloneNumber, weapon_display_name(c.lastEquippedWeapon));
            set_status(msg);
        } else {
            char msg[96];
            std::snprintf(msg, sizeof(msg), "Clone %zu: loading weapons...", cloneNumber);
            set_status(msg);
        }
        return;
    }

    // Find the currently equipped weapon in `owned` so cycling is deterministic and never has dead clicks
    int curIdx = -1;
    if (is_firearm_weapon(cur)) {
        for (int idx = 0; idx < static_cast<int>(owned.size()); ++idx) {
            if (owned[static_cast<std::size_t>(idx)] == cur) { curIdx = idx; break; }
        }
    }
    int next = curIdx + 1;
    if (next >= static_cast<int>(owned.size())) next = -1;
    c.weaponIdx = next;

    c.away = next < 0;
    const std::uint32_t targetHash = c.away ? bare_hands() : owned[static_cast<std::size_t>(next)];
    const char* targetName = (next < 0) ? "Unarmed" : weapon_display_name(targetHash);
    c.lastEquippedWeapon = (next < 0) ? 0 : targetHash;
    c.pendingEquipWeapon = c.lastEquippedWeapon;
    c.pendingEquipUntilMs = 0; // Cancel any pending auto-equip so manual L1/LB/Tab choice sticks immediately
    if (hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, targetHash, true, 0, false, false, 4);

    char msg[96];
    std::snprintf(msg, sizeof(msg), "Clone %zu: %s", cloneNumber, targetName);
    set_status(msg);
}

bool is_teammate(Ref ped, Ref player, const std::vector<CloneSlot>& clones, Ref ignorePed);
bool g_friendlyFire = false;  // the co-op rule: players can hurt each other

void resolve_aim_direction(Ref self, float stickRight, float stickUp,
                           float camFx, float camFy, float camRx, float camRy,
                           bool hasForward, float& outDx, float& outDy) {
    if (std::hypot(stickRight, stickUp) > 0.25f) {
        float dx = camFx * stickUp + camRx * stickRight;
        float dy = camFy * stickUp + camRy * stickRight;
        const float len = std::hypot(dx, dy);
        if (len > 0.001f) {
            outDx = dx / len;
            outDy = dy / len;
            return;
        }
    }
    if (hasForward && valid(self)) {
        const Vec3 fwd = A::GET_ENTITY_FORWARD_VECTOR(self);
        if (finite(fwd)) {
            const float len = std::hypot(fwd.x, fwd.y);
            if (len > 0.001f) {
                outDx = fwd.x / len;
                outDy = fwd.y / len;
                return;
            }
        }
    }
    outDx = camFx;
    outDy = camFy;
}

bool is_valid_combat_target(Ref target, Ref self, Vec3 selfPos, float maxRange,
                            Ref player, const std::vector<CloneSlot>& clones, bool hasIsDead) {
    if (!valid(target) || same(target, self) || is_teammate(target, player, clones, self)) return false;
    if (!A::DOES_ENTITY_EXIST(target)) return false;
    if (hasIsDead && A::IS_ENTITY_DEAD(target)) return false;
    const Vec3 tp = A::GET_ENTITY_COORDS(target, true);
    if (!finite(tp)) return false;
    const float d = std::hypot(tp.x - selfPos.x, tp.y - selfPos.y);
    return d >= 0.4f && d <= maxRange;
}

// Every ped in the world: a fixed buffer would drop the ones past its size, often the nearest.
std::vector<Ref> world_peds() {
    const int count = shvi::world_get_all(SHVI_ENTITY_PED, nullptr, 0);
    if (count <= 0) return {};
    std::vector<Ref> peds(static_cast<std::size_t>(count) + 16);
    const int read = shvi::world_get_all(SHVI_ENTITY_PED, peds.data(), static_cast<int>(peds.size()));
    peds.resize(static_cast<std::size_t>(std::clamp(read, 0, static_cast<int>(peds.size()))));
    return peds;
}

Ref find_combat_target(Ref self, Vec3 selfPos, float aimDx, float aimDy, float maxRange,
                       Ref player, const std::vector<CloneSlot>& clones, bool hasIsDead,
                       Ref excludeTarget = {}, bool anyDirectionUpClose = true, bool mates = false) {
    const std::vector<Ref> peds = world_peds();
    const int n = static_cast<int>(peds.size());
    Ref best{};
    float bestScore = 1e9f;
    for (int i = 0; i < n && i < static_cast<int>(peds.size()); ++i) {
        Ref p = peds[i];
        if (!valid(p) || same(p, self) || (valid(excludeTarget) && same(p, excludeTarget)) ||
            (!(mates && g_friendlyFire) && is_teammate(p, player, clones, self)) || !A::DOES_ENTITY_EXIST(p)) continue;
        if (hasIsDead && A::IS_ENTITY_DEAD(p)) continue;
        Vec3 tp = A::GET_ENTITY_COORDS(p, true);
        if (!finite(tp)) continue;
        float ox = tp.x - selfPos.x;
        float oy = tp.y - selfPos.y;
        float d = std::hypot(ox, oy);
        if (d < 0.4f || d > maxRange) continue;
        float dot = clampf((ox * aimDx + oy * aimDy) / d, -1.0f, 1.0f);
        float angDeg = std::acos(dot) * (180.0f / kPi);
        // 50-degree forward cone at range, 360-degree close-range threat lock within 6m; a pointed stick
        // narrows it to 30 degrees, so the shot goes the way the player points.
        if (anyDirectionUpClose ? angDeg > 50.0f && d > 6.0f : angDeg > 30.0f) continue;
        float score = angDeg * 1.25f + d * 1.15f;
        if (score < bestScore) {
            bestScore = score;
            best = p;
        }
    }
    return best;
}

Ref switch_aim_target_directional(Ref currentLock, int dir, Ref self, Vec3 selfPos,
                                  float camRx, float camRy, float maxRange,
                                  Ref player, const std::vector<CloneSlot>& clones, bool hasIsDead) {
    const std::vector<Ref> peds = world_peds();
    const int n = static_cast<int>(peds.size());
    std::vector<std::pair<float, Ref>> candidates;
    for (int i = 0; i < n && i < static_cast<int>(peds.size()); ++i) {
        const Ref p = peds[i];
        if (!valid(p) || same(p, self) || is_teammate(p, player, clones, self) || !A::DOES_ENTITY_EXIST(p)) continue;
        if (hasIsDead && A::IS_ENTITY_DEAD(p)) continue;
        const Vec3 tp = A::GET_ENTITY_COORDS(p, true);
        if (!finite(tp)) continue;
        const float ox = tp.x - selfPos.x;
        const float oy = tp.y - selfPos.y;
        const float d = std::hypot(ox, oy);
        if (d < 0.4f || d > maxRange) continue;
        // Project onto camera-right axis so dir=+1 moves right on screen and dir=-1 moves left
        const float screenProj = ox * camRx + oy * camRy;
        candidates.push_back({screenProj, p});
    }
    if (candidates.empty()) return {};
    std::sort(candidates.begin(), candidates.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    int curIdx = -1;
    for (int i = 0; i < static_cast<int>(candidates.size()); ++i) {
        if (valid(currentLock) && same(candidates[static_cast<std::size_t>(i)].second, currentLock)) {
            curIdx = i;
            break;
        }
    }
    const int count = static_cast<int>(candidates.size());
    if (curIdx < 0) return candidates[0].second;
    const int nextIdx = ((curIdx + (dir >= 0 ? 1 : -1)) % count + count) % count;
    return candidates[static_cast<std::size_t>(nextIdx)].second;
}

Ref update_aim_lock(Ref& currentLock, std::uint64_t& lastSwitchMs, Ref self, Vec3 selfPos,
                    float stickRight, float stickUp, float camFx, float camFy, float camRx, float camRy,
                    float maxRange, Ref player, const std::vector<CloneSlot>& clones,
                    bool hasForward, bool hasIsDead, std::uint64_t now,
                    float& outAimDx, float& outAimDy, int manualSwitchDir = 0) {
    resolve_aim_direction(self, stickRight, stickUp, camFx, camFy, camRx, camRy, hasForward, outAimDx, outAimDy);
    const bool pointing = std::hypot(stickRight, stickUp) > 0.6f;
    const bool lockValid = is_valid_combat_target(currentLock, self, selfPos, maxRange + 4.0f, player, clones, hasIsDead);
    if (!lockValid || (pointing && manualSwitchDir == 0 && now - lastSwitchMs >= 250)) {
        // No stick: keep the target, or take the nearest threat. A pointed stick takes the target that way, or none.
        if (pointing) lastSwitchMs = now;
        currentLock = find_combat_target(self, selfPos, outAimDx, outAimDy, maxRange, player, clones, hasIsDead,
                                         {}, !pointing);
        return currentLock;
    }
    if (manualSwitchDir != 0) {
        const Ref switched = switch_aim_target_directional(
            currentLock, manualSwitchDir, self, selfPos, camRx, camRy, maxRange, player, clones, hasIsDead);
        if (valid(switched)) {
            currentLock = switched;
            lastSwitchMs = now;
        }
        return currentLock;
    }
    return currentLock;
}

bool g_aimBones = false;  // GET_ENTITY_BONE_INDEX_BY_NAME and GET_WORLD_POSITION_OF_ENTITY_BONE are bound
bool g_writhe = false;    // IS_PED_IN_WRITHE is bound

Vec3 target_aim_point(Ref target, bool hasHumanPed) {
    const Vec3 tp = A::GET_ENTITY_COORDS(target, true);
    if (!finite(tp)) return tp;
    // Animals (dogs, etc.) are low to the ground: GET_ENTITY_COORDS is already their torso center.
    // Adding +0.35m aimed right over a dog's back! Use +0.0m for non-humans and +0.25m for humans.
    const bool human = !(hasHumanPed && !A::IS_PED_HUMAN(target));
    if (human && g_aimBones) {
        // Halfway between the hips and the head: the chest when standing, the body when down on the ground
        // (the fixed +0.25 m went over a downed enemy).
        const std::int32_t hi = A::GET_ENTITY_BONE_INDEX_BY_NAME(target, static_cast<std::int32_t>(0x34C53E77u));  // skel_head
        if (hi >= 0) {
            const Vec3 h = A::GET_WORLD_POSITION_OF_ENTITY_BONE(target, hi);
            // Lying down, the head is under the ped's position, and halfway passed over the body: the head itself.
            if (finite(h) && dist_sq(h, tp) < 1.5f * 1.5f && h.z < tp.z) return Vec3{h.x, h.y, h.z + 0.05f};
            if (finite(h) && dist_sq(h, tp) < 1.5f * 1.5f) return Vec3{(tp.x + h.x) * 0.5f, (tp.y + h.y) * 0.5f, (tp.z + h.z) * 0.5f};
        }
    }
    return Vec3{tp.x, tp.y, tp.z + (human ? 0.25f : 0.0f)};
}

// A ped that fights the team: in combat with player 1 or a teammate, or hostile to player 1.
struct NativeAimFlags {
    bool forward, isDead, inCombat, relation, humanPed, shapeTest, damagedBy, dying;
};

// Dead, or dying: out of the fight, the lock moves on.
bool out_of_fight(Ref p, const NativeAimFlags& f) {
    return (f.isDead && A::IS_ENTITY_DEAD(p)) || (f.dying && A::IS_PED_DEAD_OR_DYING(p, true));
}

// On the ground: writhing (the game's own flag), or knocked flat (the head at the height of the hips). Head
// height alone flickered on a wounded ped crawling, and the lock bounced between them.
bool is_down(Ref p) {
    if (g_writhe && A::IS_PED_IN_WRITHE(p)) return true;
    if (!g_aimBones) return false;
    const std::int32_t hi = A::GET_ENTITY_BONE_INDEX_BY_NAME(p, static_cast<std::int32_t>(0x34C53E77u));  // skel_head
    if (hi < 0) return false;
    const Vec3 h = A::GET_WORLD_POSITION_OF_ENTITY_BONE(p, hi), tp = A::GET_ENTITY_COORDS(p, true);
    return finite(h) && finite(tp) && h.z - tp.z < 0.2f;
}

// Fights the team: in combat with a player, hates player 1, or has already hurt a player.
bool is_hostile_to_team(Ref p, Ref player, const std::vector<CloneSlot>& clones, const NativeAimFlags& f) {
    if (f.damagedBy) {
        if (valid(player) && A::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(player, p, true, false)) return true;
        for (const auto& c : clones)
            if (valid(c.actor) && A::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(c.actor, p, true, false)) return true;
    }
    const bool hasInCombat = f.inCombat, hasRelation = f.relation;
    if (hasInCombat) {
        if (valid(player) && A::IS_PED_IN_COMBAT(p, player)) return true;
        for (const auto& c : clones)
            if (valid(c.actor) && A::IS_PED_IN_COMBAT(p, c.actor)) return true;
    }
    if (hasRelation && valid(player)) {
        const std::uint32_t rel = A::GET_RELATIONSHIP_BETWEEN_PEDS(p, player);
        return rel == 4 || rel == 5;  // dislike, hate
    }
    return false;
}

// The hostile closest to where the player points, within `cone`; `keep` (the current one) gets a wider cone
// so the assist does not flicker between two enemies.
Ref find_assist_target(Ref self, Vec3 eye, float yaw, float cone, float maxRange, Ref keep,
                       Ref player, const std::vector<CloneSlot>& clones, const NativeAimFlags& f,
                       coop_aim::State& outToward) {
    const bool hasIsDead = f.isDead, hasHumanPed = f.humanPed;
    const std::vector<Ref> peds = world_peds();
    const int n = static_cast<int>(peds.size());
    Ref best{};
    float bestScore = 1e9f;
    for (int i = 0; i < n && i < static_cast<int>(peds.size()); ++i) {
        const Ref p = peds[i];
        if (!valid(p) || same(p, self) || is_teammate(p, player, clones, self) || !A::DOES_ENTITY_EXIST(p)) continue;
        if (hasIsDead && A::IS_ENTITY_DEAD(p)) continue;
        const Vec3 tp = target_aim_point(p, hasHumanPed);
        if (!finite(tp)) continue;
        const float d = std::hypot(tp.x - eye.x, tp.y - eye.y);
        if (d < 0.6f || d > maxRange) continue;
        const coop_aim::State t = coop_aim::toward(eye.x, eye.y, eye.z, tp.x, tp.y, tp.z);
        const bool kept = valid(keep) && same(p, keep);
        const float g = std::fabs(coop_aim::wrap(t.yaw - yaw));
        if (g > (kept ? cone * 1.4f : cone)) continue;
        const float score = g + d * 0.004f - (kept ? 0.05f : 0.0f);
        if (score >= bestScore || !is_hostile_to_team(p, player, clones, f)) continue;
        bestScore = score;
        best = p;
        outToward = t;
    }
    return best;
}

// First solid thing between two points, or nothing (false).
bool probe_line(Vec3 from, Vec3 to, Ref ignore, Vec3& at, Ref* what, int options, bool* completed) {
    if (g_lineTestsOff) {
        if (completed) *completed = true;
        return false;
    }
    const std::int32_t handle = A::START_EXPENSIVE_SYNCHRONOUS_SHAPE_TEST_LOS_PROBE(from, to, -1, ignore, options);
    if (!line_test_ok()) return false;
    const auto* api = shvi::api();
    if (completed) {
        *completed = false;
        if (!handle || !SHVI_API_HAS(api, native_call_succeeded) || !api->native_call_succeeded ||
            !api->native_call_succeeded()) return false;
    }
    // 16-byte cells as Kerosene reads them (status 2 = done; hit flag in the low byte), as for the camera
    alignas(16) std::uint64_t hit[2] = {}, end[2] = {}, normal[2] = {}, entity[2] = {};
    if (A::GET_SHAPE_TEST_RESULT(handle, shvi_p2u(hit), shvi_p2u(end), shvi_p2u(normal), shvi_p2u(entity), false) != 2 ||
        (completed && !api->native_call_succeeded())) return false;
    if (!(hit[0] & 0xFF)) {
        if (completed) *completed = true;
        return false;
    }
    std::memcpy(&at, end, 3 * sizeof(float));
    if (what) std::memcpy(what, entity, sizeof(Ref));
    if (completed) *completed = finite(at);
    return finite(at);
}

// First thing on a shot line that is not part of the target (its gun, its bag): looks past those, twice at most.
bool probe_shot(Vec3 from, Vec3 to, Ref self, Ref target, Vec3& at, Ref& what) {
    Ref ignore = self;
    for (int hop = 0; hop < 3; ++hop) {
        what = {};
        if (!probe_line(from, to, ignore, at, &what)) return false;
        if (!valid(what) || same(what, target) || !A::IS_ENTITY_ATTACHED_TO_ENTITY(what, target)) return true;
        const float d = std::sqrt(dist_sq(from, to));
        if (d < 0.01f) return true;
        from = {at.x + (to.x - from.x) / d * 0.3f, at.y + (to.y - from.y) / d * 0.3f, at.z + (to.z - from.z) / d * 0.3f};
        ignore = what;
    }
    return true;
}

// First solid thing on the aim line, so the reticle, the shot and the impact agree; far away when nothing is hit.
Vec3 aim_line_point(Vec3 eye, const coop_aim::State& aim, float startOffset, Ref ignore, bool hasShapeTest) {
    float dx = 0.0f, dy = 0.0f, dz = 0.0f;
    coop_aim::direction(aim, dx, dy, dz);
    constexpr float kRange = 90.0f;
    const Vec3 from{eye.x + dx * startOffset, eye.y + dy * startOffset, eye.z + dz * startOffset};
    const Vec3 far{eye.x + dx * kRange, eye.y + dy * kRange, eye.z + dz * kRange};
    Vec3 at{};
    return hasShapeTest && probe_line(from, far, ignore, at) ? at : far;
}

// Nothing solid between the eye and the target, but the target itself (or a hand's width short of it). A person
// in the way (a teammate in the group, another hostile) does not hide it: look past them, twice at most.
bool in_sight(Vec3 eye, Vec3 tp, Ref self, bool hasShapeTest) {
    if (!hasShapeTest) return true;
    const float full = std::sqrt(dist_sq(eye, tp));
    if (full < 0.01f) return true;
    const Vec3 dir{(tp.x - eye.x) / full, (tp.y - eye.y) / full, (tp.z - eye.z) / full};
    Vec3 from = eye;
    Ref ignore = self;
    for (int hop = 0; hop < 3; ++hop) {
        Vec3 at{};
        Ref what{};
        if (!probe_line(from, tp, ignore, at, &what)) return true;
        const float d = std::sqrt(dist_sq(eye, at));
        if (d >= full - 1.0f) return true;
        if (!valid(what) || !A::IS_ENTITY_A_PED(what)) return false;
        from = {at.x + dir.x * 0.4f, at.y + dir.y * 0.4f, at.z + dir.z * 0.4f};
        ignore = what;
    }
    return false;
}

// A teammate (or player 1) stands on the line from the eye to the target point.
bool mate_on_line(Ref self, Vec3 eye, Vec3 tp, Ref player, const std::vector<CloneSlot>& clones) {
    if (g_friendlyFire) return false;
    const auto blocks = [&](Ref mate) {
        if (!valid(mate) || same(mate, self) || !A::DOES_ENTITY_EXIST(mate)) return false;
        const Vec3 m = A::GET_ENTITY_COORDS(mate, true);
        return finite(m) && coop_aim::near_segment(eye.x, eye.y, eye.z, tp.x, tp.y, tp.z, m.x, m.y, m.z + 0.2f, 0.65f);
    };
    if (blocks(player)) return true;
    for (const auto& o : clones)
        if (blocks(o.actor)) return true;
    return false;
}

struct AimCandidate {
    Ref ped{};
    Vec3 point{};
    coop_aim::State toward{};
    float dist = 0.0f;
    bool threatensMe = false;
    bool down = false;  // on the ground
    int taken = 0;      // teammates (players 2-4) holding it
};

// Hostiles to the team within range, alive, never a teammate.
std::vector<AimCandidate> hostile_candidates(Ref self, Vec3 eye, float maxRange, Ref player,
                                             const std::vector<CloneSlot>& clones, const NativeAimFlags& f) {
    std::vector<AimCandidate> out;
    for (const Ref p : world_peds()) {
        if (!valid(p) || same(p, self) || is_teammate(p, player, clones, self) || !A::DOES_ENTITY_EXIST(p)) continue;
        if (out_of_fight(p, f)) continue;
        const Vec3 tp = target_aim_point(p, f.humanPed);
        if (!finite(tp)) continue;
        const float d = std::hypot(tp.x - eye.x, tp.y - eye.y);
        if (d < 0.6f || d > maxRange || !is_hostile_to_team(p, player, clones, f)) continue;
        AimCandidate a{p, tp, coop_aim::toward(eye.x, eye.y, eye.z, tp.x, tp.y, tp.z), d, false};
        a.threatensMe = (f.inCombat && A::IS_PED_IN_COMBAT(p, self)) ||
                        (f.damagedBy && A::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(self, p, true, false));
        a.down = is_down(p);
        for (const auto& o : clones)
            if (!same(o.actor, self) && o.wasAiming && valid(o.lastAimLock) && same(o.lastAimLock, p)) ++a.taken;
        out.push_back(a);
    }
    return out;
}

// Auto: the hostile to lock. Within `maxGap` of `yaw` (or threatening this player up close). Only the three best
// are probed for sight.
int pick_auto_target(const std::vector<AimCandidate>& cands, Vec3 eye, float yaw, float maxGap,
                     Ref self, Ref exclude, bool hasShapeTest) {
    std::vector<std::pair<float, int>> order;
    for (std::size_t i = 0; i < cands.size(); ++i) {
        const auto& a = cands[i];
        if (valid(exclude) && same(a.ped, exclude)) continue;
        const float gap = std::fabs(coop_aim::wrap(a.toward.yaw - yaw));
        if (gap > maxGap && !(a.threatensMe && a.dist < 15.0f)) continue;
        order.push_back({coop_aim::acquire_score(gap, a.dist, a.threatensMe, true, a.down, a.taken), static_cast<int>(i)});
    }
    std::sort(order.begin(), order.end());
    int best = -1;
    float bestScore = 1e9f;
    for (std::size_t k = 0; k < order.size() && k < 3; ++k) {
        const auto& a = cands[static_cast<std::size_t>(order[k].second)];
        const float score = order[k].first + (in_sight(eye, a.point, self, hasShapeTest) ? 0.0f : 1.5f);
        if (score < bestScore) {
            bestScore = score;
            best = order[k].second;
        }
    }
    return best;
}

// Aim of a clone for this frame. Free: the stick turns it. Assisted: the stick turns it, a hostile close to it
// pulls it, and a shot that nearly touches one lands on it. Auto: the best hostile is locked, a flick of the
// stick switches to the next one that way, a kill chains to the nearest. c.aimLine is where the aim line meets
// the world, c.aimHit where the shot goes. Returns a point along the aim for the aiming task.
Vec3 update_free_aim(CloneSlot& c, bool fresh, const CloneInput& in, Vec3 cpos,
                     float camFx, float camFy, float camRx, float camRy, float dt, std::uint64_t now,
                     coop_aim::Mode mode, Ref player, const std::vector<CloneSlot>& clones,
                     Ref rayIgnore, float rayStart, const NativeAimFlags& f, const view_hud::Camera* through = nullptr) {
    const Vec3 eye{cpos.x, cpos.y, cpos.z + 0.6f};
    const coop_aim::Tuning tune = coop_aim::tuning(mode);
    if (through && through->ok) {
        // A player with a view of their own aims with it, as player 1 does: the shot goes to the middle of the
        // view. No lock; only the Assisted mode still turns a near miss into a hit.
        const Vec3 at = through->pos, dir = through->fwd;
        const float start = std::max(0.0f, view_hud::dot3({eye.x - at.x, eye.y - at.y, eye.z - at.z}, dir)) + rayStart + 0.1f;
        const Vec3 from{at.x + dir.x * start, at.y + dir.y * start, at.z + dir.z * start};
        const Vec3 beyond{at.x + dir.x * (start + 120.0f), at.y + dir.y * (start + 120.0f), at.z + dir.z * (start + 120.0f)};
        Vec3 hit{};
        c.aimLine = f.shapeTest && probe_line(from, beyond, rayIgnore, hit) ? hit : beyond;
        c.aimHit = c.aimLine;
        c.aim = coop_aim::toward(eye.x, eye.y, eye.z, c.aimLine.x, c.aimLine.y, c.aimLine.z);
        c.assistAim = c.aim;
        c.aimBlend = 0.0f;
        c.lastAimLock = c.keptLock = c.shotTarget = Ref{};
        c.lockEvent = nullptr;
        c.shotBlocked = false;
        c.blockedSinceMs = 0;
        if (mode == coop_aim::Mode::Assisted) {
            coop_aim::State to{};
            const Ref close = find_assist_target(c.actor, eye, c.aim.yaw, tune.coneRad, 60.0f, Ref{}, player, clones, f, to);
            const Vec3 tp = valid(close) ? target_aim_point(close, f.humanPed) : Vec3{};
            if (valid(close) && finite(tp) &&
                coop_aim::corrects(c.aim, coop_aim::toward(eye.x, eye.y, eye.z, tp.x, tp.y, tp.z), std::sqrt(dist_sq(eye, tp)), tune)) {
                c.shotTarget = close;
                c.aimHit = tp;
                c.shotBlocked = mate_on_line(c.actor, eye, tp, player, clones);
            }
        }
        float dx = 0.0f, dy = 0.0f, dz = 0.0f;
        coop_aim::direction(c.aim, dx, dy, dz);
        return Vec3{eye.x + dx * 20.0f, eye.y + dy * 20.0f, eye.z + dz * 20.0f};
    }
    if (fresh) {
        float fx = camFx, fy = camFy;
        resolve_aim_direction(c.actor, in.aimRight, in.aimUp, camFx, camFy, camRx, camRy, f.forward, fx, fy);
        c.aim = {coop_aim::heading_of(fx, fy), 0.0f};
        c.aimBlend = 0.0f;
        c.lastAimLock = {};
        c.lastAimSwitchMs = 0;
        c.flickArmed = std::hypot(in.aimRight, in.aimUp) < 0.3f;
    }
    c.shotTarget = {};
    c.lockEvent = nullptr;
    coop_aim::State aim = c.aim;
    if (mode == coop_aim::Mode::Auto) {
        const bool flick = coop_aim::flicked(c.flickArmed, in.aimRight, in.aimUp);
        Ref lock = c.lastAimLock;
        const char* why = nullptr;
        if (fresh) {
            // LT let go and pressed again within 2 s: the same target, while it still stands in sight.
            if (valid(c.keptLock) && now - c.keptMs < 2000) {
                lock = c.keptLock;
                why = "keep";
            }
            c.keptLock = {};
        }
        bool lockOk = valid(lock) && A::DOES_ENTITY_EXIST(lock) && !out_of_fight(lock, f);
        Vec3 lockPoint = lockOk ? target_aim_point(lock, f.humanPed) : Vec3{};
        if (lockOk && (!finite(lockPoint) || std::hypot(lockPoint.x - eye.x, lockPoint.y - eye.y) > 75.0f)) lockOk = false;
        if (fresh && lockOk && (is_down(lock) || !in_sight(eye, lockPoint, c.actor, f.shapeTest))) lockOk = false;
        if (!lockOk) why = nullptr;
        if (lockOk) {
            bool downNow = false;
            if (fresh || now - c.lockCheckMs >= 250) {
                c.lockCheckMs = now;
                if (in_sight(eye, lockPoint, c.actor, f.shapeTest)) c.lockSeenMs = now;
                downNow = is_down(lock);
            }
            const bool hidden = now - c.lockSeenMs > 1500;
            // A teammate kept in the line of fire for a moment: another target with a clear line, if there is one.
            const bool walled = c.blockedSinceMs && now - c.blockedSinceMs > 700;
            // A target on the ground is finished only when no standing hostile is in sight.
            if (flick || hidden || downNow || walled) {
                const auto cands = hostile_candidates(c.actor, eye, 70.0f, player, clones, f);
                int pick = -1;
                if (flick) {
                    std::vector<float> ox, oy;
                    for (const auto& a : cands) {
                        const float dx = a.point.x - lockPoint.x, dy = a.point.y - lockPoint.y;
                        ox.push_back(dx * camRx + dy * camRy);
                        oy.push_back(dx * camFx + dy * camFy);
                    }
                    pick = coop_aim::pick_switch(ox.data(), oy.data(), cands.size(), in.aimRight, in.aimUp);
                    why = "flick";
                } else {
                    // Not straight back to the target just left (they bounced between two wounded ones).
                    auto open = cands;
                    if (now - c.droppedMs < 2000)
                        open.erase(std::remove_if(open.begin(), open.end(), [&](const AimCandidate& a) { return same(a.ped, c.droppedLock); }),
                                   open.end());
                    pick = pick_auto_target(open, eye, c.aim.yaw, coop_aim::kPi, c.actor, lock, f.shapeTest);
                    if (pick >= 0) {
                        const Ref chosen = open[static_cast<std::size_t>(pick)].ped;
                        pick = -1;
                        for (std::size_t k = 0; k < cands.size(); ++k)
                            if (same(cands[k].ped, chosen)) pick = static_cast<int>(k);
                    }
                    if (pick >= 0 && (!in_sight(eye, cands[static_cast<std::size_t>(pick)].point, c.actor, f.shapeTest) ||
                                      (!hidden && cands[static_cast<std::size_t>(pick)].down) ||
                                      (walled && mate_on_line(c.actor, eye, cands[static_cast<std::size_t>(pick)].point, player, clones))))
                        pick = -1;
                    why = hidden ? "hidden" : downNow ? "down" : "clear-line";
                    if (walled) c.blockedSinceMs = now;  // look again in a moment, not every frame
                }
                if (pick >= 0) {
                    if (!flick) {
                        c.droppedLock = lock;
                        c.droppedMs = now;
                    }
                    lock = cands[static_cast<std::size_t>(pick)].ped;
                    lockPoint = cands[static_cast<std::size_t>(pick)].point;
                    c.lockSeenMs = now;
                } else if (flick) {
                    why = "flick-none";
                } else if (!hidden) {
                    why = nullptr;  // down, and nobody standing in sight: finish it
                } else {
                    // Out of sight and nobody else in sight: let it go rather than shoot walls, and do not take it
                    // back for a moment.
                    c.droppedLock = lock;
                    c.droppedMs = now;
                    lockOk = false;
                    why = "lost";
                }
            }
        } else if (fresh || valid(c.lastAimLock) || now - c.lastAimSwitchMs >= 150) {
            // Nothing held: take the best hostile ahead (anywhere on a fresh aim), chaining from the last target.
            c.lastAimSwitchMs = now;
            const bool chain = valid(c.lastAimLock);
            const bool pointing = std::hypot(in.aimRight, in.aimUp) >= coop_aim::kStickDeadzone;
            if (pointing && !fresh) coop_aim::steer(c.aim.yaw, in.aimRight, in.aimUp, camFx, camFy, camRx, camRy, dt);
            const auto cands = hostile_candidates(c.actor, eye, 60.0f, player, clones, f);
            // Holding LT is enough: all around, unless the stick points somewhere.
            const float gap = pointing && !fresh && !chain ? tune.coneRad : coop_aim::kPi;
            const Ref dropped = now - c.droppedMs < 1500 ? c.droppedLock : Ref{};
            int pick = pick_auto_target(cands, eye, c.aim.yaw, gap, c.actor, dropped, f.shapeTest);
            if (pick >= 0 && !in_sight(eye, cands[static_cast<std::size_t>(pick)].point, c.actor, f.shapeTest)) pick = -1;
            lock = {};
            if (pick >= 0) {
                lock = cands[static_cast<std::size_t>(pick)].ped;
                lockPoint = cands[static_cast<std::size_t>(pick)].point;
                c.lockSeenMs = now;
                c.lockCheckMs = now;
                why = chain ? "chain" : "acquire";
            }
            lockOk = valid(lock);
        } else if (std::hypot(in.aimRight, in.aimUp) >= coop_aim::kStickDeadzone) {
            coop_aim::steer(c.aim.yaw, in.aimRight, in.aimUp, camFx, camFy, camRx, camRy, dt);
        }
        if (lockOk) {
            const coop_aim::State to = coop_aim::toward(eye.x, eye.y, eye.z, lockPoint.x, lockPoint.y, lockPoint.z);
            // Slides to the target in a tenth of a second, then follows it.
            c.aim = fresh ? to : coop_aim::blend(c.aim, to, 1.0f - std::exp(-tune.rate * dt));
            c.assistAim = to;
            c.shotTarget = lock;
            c.aimBlend = 1.0f;
        } else {
            lock = {};
            c.aimBlend = 0.0f;
        }
        c.lockEvent = why;
        if (why && std::strcmp(why, "flick-none") != 0) c.lockChosen = std::strcmp(why, "flick") == 0 || std::strcmp(why, "keep") == 0;
        c.lastAimLock = lock;
        aim = c.aim;
    } else {
        coop_aim::steer(c.aim.yaw, in.aimRight, in.aimUp, camFx, camFy, camRx, camRy, fresh ? 1.0f : dt);
        if (tune.coneRad <= 0.0f) {
            c.lastAimLock = {};
        } else if (fresh || now - c.lastAimSwitchMs >= 100) {
            c.lastAimSwitchMs = now;
            coop_aim::State toward{};
            const Ref target = find_assist_target(c.actor, eye, c.aim.yaw, tune.coneRad, 60.0f, c.lastAimLock, player,
                                                  clones, f, toward);
            if (valid(target)) {
                if (!valid(c.lastAimLock) || !same(target, c.lastAimLock)) c.aimBlend = std::min(c.aimBlend, 0.25f);
                c.assistAim = toward;
            }
            c.lastAimLock = target;
        }
        c.aimBlend = fresh && valid(c.lastAimLock) ? 1.0f : coop_aim::settle(c.aimBlend, valid(c.lastAimLock), tune.rate, dt);
        // A pull, not a lock: the stick keeps a share of the aim.
        aim = coop_aim::blend(c.aim, c.assistAim, c.aimBlend * 0.7f);
        if (valid(c.lastAimLock)) {
            const Vec3 tp = target_aim_point(c.lastAimLock, f.humanPed);
            if (finite(tp) && coop_aim::corrects(aim, coop_aim::toward(eye.x, eye.y, eye.z, tp.x, tp.y, tp.z),
                                                 std::sqrt(dist_sq(eye, tp)), tune)) {
                c.shotTarget = c.lastAimLock;
            }
        }
    }
    c.aimLine = aim_line_point(eye, aim, rayStart, rayIgnore, f.shapeTest);
    c.aimHit = c.aimLine;
    c.shotBlocked = false;
    if (valid(c.shotTarget)) {
        const Vec3 tp = target_aim_point(c.shotTarget, f.humanPed);
        if (finite(tp)) {
            c.aimHit = tp;
            // The assist never shoots through a teammate.
            c.shotBlocked = mate_on_line(c.actor, eye, tp, player, clones);
        }
    }
    if (!c.shotBlocked) c.blockedSinceMs = 0;
    else if (!c.blockedSinceMs) c.blockedSinceMs = now;
    float dx = 0.0f, dy = 0.0f, dz = 0.0f;
    coop_aim::direction(aim, dx, dy, dz);
    return Vec3{eye.x + dx * 20.0f, eye.y + dy * 20.0f, eye.z + dz * 20.0f};
}

// The line a bullet travels: from a little ahead of the muzzle to 1.5 m past the aim point.
void bullet_segment(Vec3& from, Vec3& to) {
    const Vec3 aimPos = to;
    // Extend ray 1.5m through the target center so it reliably connects with small or moving peds
    float dx = aimPos.x - from.x, dy = aimPos.y - from.y, dz = aimPos.z - from.z;
    float len = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (len > 0.05f) {
        const float ux = dx / len, uy = dy / len, uz = dz / len;
        // Clamp start offset proportionally to distance so close-range animals (e.g. dogs <1m) are never skipped
        const float startOff = std::min(0.55f, len * 0.25f);
        from = Vec3{from.x + ux * startOff, from.y + uy * startOff, from.z + uz * startOff};
        to = Vec3{aimPos.x + ux * 1.5f, aimPos.y + uy * 1.5f, aimPos.z + uz * 1.5f};
    }
}

void emit_bullet_ray(Ref shooter, std::uint32_t weaponHash, Vec3 from, Vec3 to,
                     bool hasShootIgnore, bool hasShootBullet, Ref through = {}) {
    bullet_segment(from, to);
    if (hasShootIgnore) {
        A::SHOOT_SINGLE_BULLET_BETWEEN_COORDS_IGNORE_ENTITY(
            from, to, 35, true, weaponHash, shooter, true, 250.0f, false, valid(through) ? through : shooter, Ref{});
    } else if (hasShootBullet) {
        A::SHOOT_SINGLE_BULLET_BETWEEN_COORDS(
            from, to, 35, true, weaponHash, shooter, false, 250.0f, false);
    }
}

void fire_assisted_bullet(Ref shooter, std::uint32_t weaponHash, Vec3 aimPos,
                          std::uint64_t& lastShotMs, std::uint64_t now,
                          bool hasWpnGroup, bool hasShootIgnore, bool hasShootBullet) {
    if ((!hasShootIgnore && !hasShootBullet) || !valid(shooter) || !is_firearm_weapon(weaponHash)) return;
    std::uint64_t intervalMs = 220;
    int pellets = 1;
    float spread = 0.0f;
    if (hasWpnGroup) {
        const std::uint32_t grp = A::GET_WEAPONTYPE_GROUP(weaponHash);
        if (grp == joaat("GROUP_SMG")) { intervalMs = 95; }
        else if (grp == joaat("GROUP_MG")) { intervalMs = 105; }
        else if (grp == joaat("GROUP_RIFLE")) { intervalMs = 135; }
        else if (grp == joaat("GROUP_SHOTGUN")) { intervalMs = 800; pellets = 5; spread = 0.04f; }
        else if (grp == joaat("GROUP_SNIPER")) { intervalMs = 1100; }
        else if (grp == joaat("GROUP_PISTOL")) { intervalMs = 260; }
    }
    if (now - lastShotMs < intervalMs) return;
    lastShotMs = now;

    // Originate from shooter chest height so native aim-cam pitch quirks never deflect the assisted ray
    Vec3 from = A::GET_ENTITY_COORDS(shooter, true);
    from.z += 0.55f;
    for (int i = 0; i < pellets; ++i) {
        Vec3 to = aimPos;
        if (spread > 0.0f) {
            float dist = std::hypot(aimPos.x - from.x, aimPos.y - from.y);
            float r = spread * dist;
            to.x += r * (static_cast<float>(std::rand() % 200) / 100.0f - 1.0f);
            to.y += r * (static_cast<float>(std::rand() % 200) / 100.0f - 1.0f);
            to.z += r * 0.5f * (static_cast<float>(std::rand() % 200) / 100.0f - 1.0f);
        }
        emit_bullet_ray(shooter, weaponHash, from, to, hasShootIgnore, hasShootBullet);
    }
}

// A step on the game that may freeze it: noted in a file before it is taken, and again once the game has gone on
// for a while. A start that finds a step begun and never finished knows it froze the game, and leaves it out.
// Deleting the file gives it another chance.
class Trial {
public:
    explicit Trial(const char* name) : name_(name) {}
    bool allowed() {
        if (!loaded_) {
            loaded_ = true;
            const auto root = coop_input::PackageRoot();
            if (!root.empty()) path_ = root / (std::string("trial-") + name_ + ".txt");
            std::string word;
            if (std::ifstream in{path_}; in) in >> word;
            done_ = word == "ok";
            blocked_ = word == "trying" || word == "off";
            if (word == "trying") write("off");
            if (blocked_) say("left out: the game froze on it before (delete its trial file to try again)");
        }
        return !blocked_;
    }
    void begin(std::uint64_t now) {
        if (done_ || sinceMs_) return;
        sinceMs_ = now;
        write("trying");
        say("tried for the first time");
    }
    void poll(std::uint64_t now) {
        if (done_ || !sinceMs_ || now - sinceMs_ < 6000) return;
        done_ = true;
        write("ok");
        say("works");
    }
    bool settled() const { return done_ || !sinceMs_; }

private:
    void write(const char* word) {
        if (path_.empty()) return;
        std::ofstream(path_, std::ios::trunc) << word;
    }
    void say(const char* what) {
        char line[160];
        std::snprintf(line, sizeof(line), "story_probe: step '%s' %s", name_, what);
        shvi::api()->log(line);
    }
    const char* name_;
    std::filesystem::path path_;
    bool loaded_ = false, blocked_ = false, done_ = false;
    std::uint64_t sinceMs_ = 0;
};

// Natives of the magazine and of the reload task, looked up once in run().
bool g_emptyMagazine = false, g_reloadTask = false, g_reloadRead = false;

// Player 2's shots are lines drawn by us, so the game sees their gun always loaded and refuses to reload it:
// its magazine is emptied first, by taking the whole stock away for a moment. Never with SET_AMMO_IN_CLIP: in build
// 1794606036 its second value is an address, not a weapon's hash, and the game faults and stops (VODKA 0.9.2,
// 31 December 2026). With the arms already busy MAKE_PED_RELOAD can do nothing, tick_reload sees it.
std::uint32_t ammo_debit_reason();
void empty_magazine(Ref ped, std::uint32_t weapon) {
    if (!g_emptyMagazine) return;
    const std::uint32_t type = A::GET_PED_AMMO_TYPE_FROM_WEAPON(ped, weapon);
    const int stock = type ? A::GET_PED_AMMO_BY_TYPE(ped, type) : 0;
    if (stock <= 0 || stock > 100000) return;
    A::SET_PED_AMMO_BY_TYPE(ped, type, 0, ammo_debit_reason());
    A::SET_PED_AMMO_BY_TYPE(ped, type, stock, 0);
}

void start_reload(CloneSlot& c, std::uint32_t weapon, int full, std::uint64_t now, bool hasReload) {
    empty_magazine(c.actor, weapon);
    if (hasReload) A::MAKE_PED_RELOAD(c.actor);
    c.clipWeapon = weapon;
    c.clipAmmoLeft = full;
    c.reloadUntilMs = now + 1800;
    c.reloadStartMs = now;
    c.reloadStage = 1;
}

// A new magazine asked by the player: the animation, and the rounds the shots are counted from.
bool reload_clone(CloneSlot& c, std::uint32_t weapon, std::uint64_t now, bool hasReload, bool hasMaxClip, bool realAmmo) {
    if (!is_firearm_weapon(weapon) || !hasReload || now < c.reloadUntilMs) return false;
    const auto* known = coop_inventory::find(weapon);
    if (known && known->kind == coop_inventory::Kind::Melee) return false;
    int cap = hasMaxClip ? A::GET_MAX_AMMO_IN_CLIP(c.actor, weapon) : 30;
    if (cap <= 0 || cap > 500) cap = 30;
    int full = cap;
    if (realAmmo) {
        const std::uint32_t type = A::GET_PED_AMMO_TYPE_FROM_WEAPON(c.actor, weapon);
        full = std::clamp(type ? A::GET_PED_AMMO_BY_TYPE(c.actor, type) : 0, 0, cap);
    }
    if (full <= 0 || (c.clipWeapon == weapon && c.clipAmmoLeft >= full)) return false;
    start_reload(c, weapon, full, now, hasReload);
    return true;
}

// True while the reload has the body: a walk or aim order would cut it short.
bool tick_reload(CloneSlot& c, std::uint64_t now, bool inVehicle) {
    if (!c.reloadStartMs) return false;
    const auto age = now - c.reloadStartMs;
    const bool running = g_reloadRead && A::IS_PED_RELOADING(c.actor);
    if (c.reloadStage == 1 && !running && age >= 150 && age < 600 && g_reloadTask && g_reloadRead && !inVehicle) {
        A::TASK_RELOAD_WEAPON(c.actor, true);
        c.reloadStage = 2;
        c.reloadUntilMs = now + 2600;
        c.wasMoving = false;
        c.lastTaskHdgRad = -10.0f;
        return true;
    }
    const bool own = c.reloadStage >= 2;
    if (c.reloadStage == 2 && running) c.reloadStage = 3;
    // Its own task never began, or it has ended.
    const bool over = now >= c.reloadUntilMs || (own && ((c.reloadStage == 3 && !running) || (c.reloadStage == 2 && age >= 900)));
    if (!over) return own;
    c.reloadStartMs = 0;
    c.reloadStage = 0;
    c.reloadUntilMs = now;
    if (own) c.wasAiming = c.wasMoving = false;  // the aim or the walk is given again
    return false;
}

// Player 1 under their teammates' fire (the "fight each other" rule): the shot that would kill them puts them
// on the ground instead, to be revived as the others are. Their death is the game's: hospital and loading.
struct PlayerOneFall {
    Ref ped{};
    bool watch = false;   // the rule is on and they stand on their feet
    bool asked = false;   // a shot has just done it
    float loss = 0.0f;    // the most a hit took from them lately, share of their health
};
PlayerOneFall g_p1Fall;

// Where a line from `from` through `to` passes a standing body at `at`: 0 beside it, 1 the body, 2 the head.
int line_meets_body(Vec3 from, Vec3 to, Vec3 at) {
    const float dx = to.x - from.x, dy = to.y - from.y, dz = to.z - from.z;
    const float flat = dx * dx + dy * dy;
    if (!(flat > 1e-4f)) return 0;
    const float t = ((at.x - from.x) * dx + (at.y - from.y) * dy) / flat;
    if (!(t > 0.0f)) return 0;
    if (std::hypot(from.x + dx * t - at.x, from.y + dy * t - at.y) > 0.34f) return 0;
    const float z = from.z + dz * t - at.z;
    return z < -1.05f || z > 0.95f ? 0 : z > 0.55f ? 2 : 1;
}

// Where a clone's shot starts: its gun, else its chest.
Vec3 clone_muzzle(Ref actor, bool hasWpnEnt) {
    Vec3 from = A::GET_ENTITY_COORDS(actor, true);
    from.z += 0.45f;
    if (hasWpnEnt) {
        Ref gun = A::GET_CURRENT_PED_WEAPON_ENTITY_INDEX(actor, 0);
        if (valid(gun) && A::DOES_ENTITY_EXIST(gun)) {
            Vec3 gp = A::GET_ENTITY_COORDS(gun, true);
            if (finite(gp)) from = gp;
        }
    }
    return from;
}

bool ammo_trace_enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("TWINPORT_AMMO_TRACE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

std::uint32_t ammo_debit_reason() {
    static const std::uint32_t reason = []() -> std::uint32_t {
        const char* value = std::getenv("TWINPORT_AMMO_USE_REASON");
        // The native removal path accepts the same "used" reason passed by the title scripts.
        return value && std::strcmp(value, "0") == 0 ? 0 : joaat("used");
    }();
    return reason;
}

void fire_clone_weapon(CloneSlot& c, std::uint32_t weaponHash, Vec3 aimPos, std::uint64_t now,
                       bool hasWpnGroup, bool hasMaxClip, bool hasReload, bool hasWpnEnt,
                       bool hasShootIgnore, bool hasShootBullet, bool realAmmo,
                       Ref player, const std::vector<CloneSlot>& clones, bool hasShapeTest,
                       Ref drivingVehicle = {}) {  // the vehicle the shooter sits in: shots leave by the window
    if ((!hasShootIgnore && !hasShootBullet) || weaponHash == 0 || now < c.reloadUntilMs) return;

    std::uint64_t intervalMs = 250;
    int pellets = 1;
    float spread = 0.0f;
    if (hasWpnGroup) {
        const std::uint32_t grp = A::GET_WEAPONTYPE_GROUP(weaponHash);
        if (grp == joaat("GROUP_SMG")) { intervalMs = 90; }
        else if (grp == joaat("GROUP_MG")) { intervalMs = 100; }
        else if (grp == joaat("GROUP_RIFLE")) { intervalMs = 130; }
        else if (grp == joaat("GROUP_SHOTGUN")) { intervalMs = 850; pellets = 6; spread = 0.05f; }
        else if (grp == joaat("GROUP_SNIPER")) { intervalMs = 1200; }
        else if (grp == joaat("GROUP_PISTOL")) { intervalMs = 300; }
    }
    if (now - c.lastShotMs < intervalMs) return;

    // 4PlayersCoop v1.1.0 (vyksav), adapted to TwinPort's Smart Combat rays on 2026-12-18.
    const auto* api = shvi::api();
    const auto dispatched = [api] {
        return SHVI_API_HAS(api, native_call_succeeded) && api->native_call_succeeded &&
            api->native_call_succeeded();
    };
    const bool logAmmo = ammo_trace_enabled() && realAmmo && api && api->log;
    std::uint32_t ammoType = 0;
    int stock = 0;
    if (realAmmo) {
        ammoType = A::GET_PED_AMMO_TYPE_FROM_WEAPON(c.actor, weaponHash);
        if (!dispatched() || !ammoType) return;
        stock = A::GET_PED_AMMO_BY_TYPE(c.actor, ammoType);
        if (!dispatched()) return;
        if (weaponHash == c.clipWeapon)
            c.clipAmmoLeft = std::clamp(c.clipAmmoLeft, 0, std::max(0, stock));
        if (stock <= 0) {
            if (logAmmo && now - c.lastAmmoEmptyTraceMs >= 1000) {
                c.lastAmmoEmptyTraceMs = now;
                char msg[168];
                std::snprintf(msg, sizeof(msg),
                              "coop ammo: empty ms=%llu slot=%zu weapon=%08X type=%08X stock=%d",
                              static_cast<unsigned long long>(now), c.slotId, weaponHash, ammoType, stock);
                api->log(msg);
            }
            return;
        }
    }

    if (weaponHash != c.clipWeapon) {
        c.clipWeapon = weaponHash;
        int cap = hasMaxClip ? A::GET_MAX_AMMO_IN_CLIP(c.actor, weaponHash) : 30;
        if (cap <= 0 || cap > 500) cap = 30;
        c.clipAmmoLeft = realAmmo ? std::min(cap, stock) : cap;
    }
    if (c.clipAmmoLeft <= 0) {
        start_reload(c, weaponHash, 0, now, hasReload);
        const bool reloadDispatched = logAmmo && hasReload && dispatched();
        int cap = hasMaxClip ? A::GET_MAX_AMMO_IN_CLIP(c.actor, weaponHash) : 30;
        if (cap <= 0 || cap > 500) cap = 30;
        int after = -1;
        if (realAmmo) {
            after = A::GET_PED_AMMO_BY_TYPE(c.actor, ammoType);
            if (!dispatched()) after = -1;
        }
        c.clipAmmoLeft = realAmmo ? std::clamp(after, 0, cap) : cap;
        if (logAmmo) {
            char msg[208];
            std::snprintf(msg, sizeof(msg),
                          "coop ammo: reload ms=%llu slot=%zu weapon=%08X type=%08X before=%d dispatch=%u after=%d clip=%d",
                          static_cast<unsigned long long>(now), c.slotId, weaponHash, ammoType, stock,
                          static_cast<unsigned>(reloadDispatched), after, c.clipAmmoLeft);
            api->log(msg);
        }
        return;
    }
    const Vec3 from = clone_muzzle(c.actor, hasWpnEnt);
    if (valid(drivingVehicle)) {
        // Their own car does not stop it; a teammate does, unless players may fight each other.
        Vec3 at{};
        Ref hit{};
        bool completed = false;
        const bool hitSomething = finite(from) && finite(aimPos) && hasShapeTest &&
            probe_line(from, aimPos, drivingVehicle, at, &hit, 7, &completed);
        if (!completed || (hitSomething && !g_friendlyFire && is_teammate(hit, player, clones, c.actor))) {
            c.shotBlocked = true;
            c.lastShotMs = now;
            return;
        }
    }
    // A held target: the real line from the gun decides. A teammate on it holds the shot; a wall makes Auto look
    // for another target (the eye saw the target, the gun does not).
    if (valid(c.shotTarget) && hasShapeTest) {
        Vec3 a = from, b = aimPos, at{};
        bullet_segment(a, b);
        Ref what{};
        if (probe_shot(a, b, c.actor, c.shotTarget, at, what) && !same(what, c.shotTarget)) {
            if (valid(what) && !g_friendlyFire && is_teammate(what, player, clones, c.actor)) {
                c.shotBlocked = true;
                c.lastShotMs = now;  // look again at the next shot
                return;
            }
            // Cover (a car, a wall) between the gun and the chest: the head, if it shows above it.
            if ((!valid(what) || !A::IS_ENTITY_A_PED(what)) && std::sqrt(dist_sq(a, at)) < std::sqrt(dist_sq(a, aimPos)) - 0.6f) {
                bool headClear = false;
                if (!valid(drivingVehicle) && g_aimBones) {
                    const std::int32_t hi = A::GET_ENTITY_BONE_INDEX_BY_NAME(c.shotTarget, static_cast<std::int32_t>(0x34C53E77u));
                    const Vec3 head = hi >= 0 ? A::GET_WORLD_POSITION_OF_ENTITY_BONE(c.shotTarget, hi) : Vec3{};
                    Vec3 ha = from, hb = head, hat{};
                    Ref hwhat{};
                    if (hi >= 0 && finite(head)) {
                        bullet_segment(ha, hb);
                        headClear = !probe_shot(ha, hb, c.actor, c.shotTarget, hat, hwhat) || same(hwhat, c.shotTarget);
                        if (headClear) aimPos = head;
                    }
                }
                // Auto looks for a target in the open, unless the player picked this one.
                if (!headClear && !c.lockChosen) c.lockSeenMs = 0;
            }
        }
    }
    if (g_friendlyFire && g_p1Fall.watch && valid(g_p1Fall.ped) && finite(from)) {
        const Vec3 at = A::GET_ENTITY_COORDS(g_p1Fall.ped, true);
        const int met = finite(at) ? line_meets_body(from, aimPos, at) : 0;
        if (met) {
            const float most = static_cast<float>(std::max(1, A::GET_ENTITY_MAX_HEALTH(g_p1Fall.ped, false)));
            const float left = static_cast<float>(A::GET_ENTITY_HEALTH(g_p1Fall.ped)) / most;
            const bool kills = met == 2 || left <= std::max(0.34f, g_p1Fall.loss * 1.3f) ||
                (pellets > 1 && left < 0.8f && dist_sq(from, at) < 8.0f * 8.0f);
            Vec3 a = from, b = aimPos, stop{};
            bullet_segment(a, b);
            Ref what{};
            const bool covered = kills && hasShapeTest && !g_lineTestsOff &&
                probe_shot(a, b, c.actor, g_p1Fall.ped, stop, what) && !same(what, g_p1Fall.ped);
            if (kills && !covered) {
                g_p1Fall.asked = true;
                // The shot is seen and heard, past them.
                const float ax = aimPos.x - from.x, ay = aimPos.y - from.y;
                const float d = std::max(0.1f, std::hypot(ax, ay));
                const float aside = 1.2f * std::max(1.0f, d / std::max(1.0f, std::sqrt(dist_sq(from, at))));
                aimPos.x += ay / d * aside;
                aimPos.y -= ax / d * aside;
                pellets = 1;
                spread = 0.0f;
            }
        }
    }
    bool sent = false;
    for (int i = 0; i < pellets; ++i) {
        Vec3 to = aimPos;
        if (spread > 0.0f) {
            float dist = std::hypot(aimPos.x - from.x, aimPos.y - from.y);
            float r = spread * dist;
            to.x += r * (static_cast<float>(std::rand() % 200) / 100.0f - 1.0f);
            to.y += r * (static_cast<float>(std::rand() % 200) / 100.0f - 1.0f);
            to.z += r * 0.5f * (static_cast<float>(std::rand() % 200) / 100.0f - 1.0f);
        }
        emit_bullet_ray(c.actor, weaponHash, from, to, hasShootIgnore, hasShootBullet, drivingVehicle);
        sent = dispatched() || sent;
    }
    c.lastShotMs = now;
    if (!sent) return;
    --c.clipAmmoLeft;
    c.shotAt = aimPos;
    if (realAmmo) {
        const int remaining = A::GET_PED_AMMO_BY_TYPE(c.actor, ammoType);
        const bool observed = dispatched();
        const bool write = observed && remaining == stock;
        if (write)
            A::SET_PED_AMMO_BY_TYPE(c.actor, ammoType, stock - 1, ammo_debit_reason());
        const bool wrote = logAmmo && write && dispatched();
        const int after = write ? A::GET_PED_AMMO_BY_TYPE(c.actor, ammoType) : remaining;
        const bool readBack = write ? dispatched() : observed;
        if (readBack) c.clipAmmoLeft = std::clamp(c.clipAmmoLeft, 0, std::max(0, after));
        if (logAmmo) {
            char msg[240];
            std::snprintf(msg, sizeof(msg),
                          "coop ammo: fired ms=%llu slot=%zu weapon=%08X type=%08X clip=%d before=%d post_ray=%d setter=%u/%u post_set=%d",
                          static_cast<unsigned long long>(now), c.slotId, weaponHash, ammoType, c.clipAmmoLeft, stock,
                          observed ? remaining : -1, static_cast<unsigned>(write), static_cast<unsigned>(wrote),
                          readBack ? after : -1);
            api->log(msg);
        }
    }
}

bool is_teammate(Ref ped, Ref player, const std::vector<CloneSlot>& clones, Ref ignorePed = {}) {
    // Same ped: same reference, or the same engine object behind two references. The low half alone is
    // shared by every ped, so it made every ped a teammate (or none, when skipping `self`).
    const auto matches_ref = [](Ref a, Ref b) {
        if (!valid(a) || !valid(b)) return false;
        if (same(a, b)) return true;
        const shvi_api* api = shvi::api();
        if (!api || !SHVI_API_HAS(api, entity_ptr) || !api->entity_ptr) return false;
        const void* pa = api->entity_ptr(&a);
        return pa && pa == api->entity_ptr(&b);
    };
    if (!valid(ped) || matches_ref(ped, ignorePed)) return false;
    if (matches_ref(ped, player)) return true;
    for (const auto& c : clones) {
        if (matches_ref(ped, c.actor)) return true;
    }
    return false;
}

constexpr int kDriverSeat = -1;
constexpr std::uint64_t kAutoReviveDelayMs = 5000;
constexpr int kVehicleEntryTimeoutMs = 8000;

void clear_clone_veh_target(CloneSlot& c) {
    c.targetVeh = {};
    c.targetSeat = -2;
    c.targetVehUntilMs = 0;
}

// Bounded reseating adapted from 4PlayersCoop v2.1.0 (vyksav, 07e2114).
bool take_assigned_seat_retry(CloneSlot& clone, std::uint64_t now) {
    if (!clone.usesNpcAppearance || !valid(clone.assignedVeh) || !clone.retryAssignedSeatAtMs ||
        now < clone.retryAssignedSeatAtMs || now >= clone.assignedVehUntilMs ||
        now < clone.leavePendingUntilMs) return false;
    clone.retryAssignedSeatAtMs = 0;
    return true;
}

bool seat_occupied(Ref vehicle, int seat, Ref except = {}) {
    const Ref occupant = A::GET_PED_IN_VEHICLE_SEAT(vehicle, seat);
    return valid(occupant) && !same(occupant, except) && A::DOES_ENTITY_EXIST(occupant);
}

bool seat_free(Ref vehicle, int seat, bool hasSeatFree) {
    return !seat_occupied(vehicle, seat) && (!hasSeatFree || A::IS_VEHICLE_SEAT_FREE(vehicle, seat));
}

// Only a confirmed passenger seat may own the aim task's cleanup.
int passenger_aim_seat(Ref vehicle, Ref actor, int passengerCount) {
    const auto* api = shvi::api();
    if (!valid(vehicle) || !SHVI_API_HAS(api, native_call_succeeded) || !api->native_call_succeeded) return -2;
    for (int seat = 0; seat < passengerCount; ++seat) {
        const Ref occupant = A::GET_PED_IN_VEHICLE_SEAT(vehicle, seat);
        if (!api->native_call_succeeded()) return -2;
        if (same(occupant, actor)) return seat;
    }
    return -2;
}

bool take_passenger_aim_cleanup(CloneSlot& clone, Ref vehicle) {
    const auto taskVehicle = std::exchange(clone.passengerAimVehicle, Ref{});
    const int seat = std::exchange(clone.passengerAimSeat, -2);
    const auto* api = shvi::api();
    if (seat < 0 || !same(taskVehicle, vehicle) ||
        !SHVI_API_HAS(api, native_call_succeeded) || !api->native_call_succeeded) return false;
    const Ref occupant = A::GET_PED_IN_VEHICLE_SEAT(vehicle, seat);
    return api->native_call_succeeded() && same(occupant, clone.actor);
}

struct VehicleApproach {
    Ref vehicle{};
    int seat = -2;
};

VehicleApproach get_vehicle_approach(Ref actor, bool hasEntering) {
    if (hasEntering) {
        const Ref vehicle = A::GET_VEHICLE_PED_IS_ENTERING(actor, false);
        if (valid(vehicle) && A::DOES_ENTITY_EXIST(vehicle)) {
            return {vehicle, std::max(kDriverSeat, A::GET_SEAT_PED_IS_TRYING_TO_ENTER(actor))};
        }
    }
    return {};
}

bool seat_reserved(Ref vehicle, int seat, const VehicleApproach& playerApproach,
                   const std::vector<CloneSlot>& clones, Ref actor, std::uint64_t now) {
    if (same(playerApproach.vehicle, vehicle) && playerApproach.seat == seat) return true;
    for (const auto& clone : clones) {
        if (!same(clone.actor, actor) && same(clone.targetVeh, vehicle) &&
            clone.targetSeat == seat && now < clone.targetVehUntilMs) return true;
    }
    return false;
}

std::optional<int> free_passenger_seat(Ref vehicle, bool hasSeatFree,
                                       const VehicleApproach& playerApproach,
                                       const std::vector<CloneSlot>& clones, Ref actor, std::uint64_t now) {
    const int count = std::clamp(A::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(vehicle), 0, 16);
    for (int seat = 0; seat < count; ++seat) {
        if (seat_free(vehicle, seat, hasSeatFree) &&
            !seat_reserved(vehicle, seat, playerApproach, clones, actor, now)) return seat;
    }
    return std::nullopt;
}

std::optional<int> choose_vehicle_seat(Ref vehicle, bool hasSeatFree,
                                       const VehicleApproach& playerApproach,
                                       const std::vector<CloneSlot>& clones, Ref actor, std::uint64_t now) {
    if (seat_free(vehicle, kDriverSeat, hasSeatFree) &&
        !seat_reserved(vehicle, kDriverSeat, playerApproach, clones, actor, now)) return kDriverSeat;
    return free_passenger_seat(vehicle, hasSeatFree, playerApproach, clones, actor, now);
}

// 4PlayersCoop v2.1.0 (vyksav, 07e2114): the holder may reclaim its empty reserved wheel.
bool can_reclaim_guarded_wheel(Ref vehicle, Ref actor, Ref guardVehicle, Ref guardDriver,
                              const VehicleApproach& playerApproach,
                              const std::vector<CloneSlot>& clones, std::uint64_t now) {
    if (!same(vehicle, guardVehicle) || !same(actor, guardDriver) ||
        seat_reserved(vehicle, kDriverSeat, playerApproach, clones, actor, now)) return false;
    const Ref occupant = A::GET_PED_IN_VEHICLE_SEAT(vehicle, kDriverSeat);
    const auto* api = shvi::api();
    return SHVI_API_HAS(api, native_call_succeeded) && api->native_call_succeeded &&
        api->native_call_succeeded() && !valid(occupant);
}

struct ProtectedDriver {
    Ref vehicle{};
    Ref driver{};
    int doorLockStatus = 0;
    bool playerLock = false;
    std::uint64_t lastAtWheelMs = 0;
    std::uint64_t returnDriverUntilMs = 0;
};

struct PassengerEntry {
    bool redirecting = false;
    Ref nearest{};
    std::uint64_t checkAgainMs = 0;

    void redirect(bool enabled) {
        if (enabled != redirecting &&
            SetEnvironmentVariableA("LARP_COOP_PASSENGER_REDIRECT", enabled ? "1" : "0")) {
            redirecting = enabled;
        }
    }

    bool take_request() const {
        char signal[2]{};
        if (GetEnvironmentVariableA("LARP_COOP_PASSENGER_REQUEST", signal, sizeof(signal)) != 1 || signal[0] != '1') {
            return false;
        }
        return SetEnvironmentVariableA("LARP_COOP_PASSENGER_REQUEST", "0") != 0;
    }

    Ref nearby_vehicle(Vec3 pos, std::uint64_t now, bool refresh) {
        if (refresh || now >= checkAgainMs) {
            nearest = find_nearest_vehicle(pos, kPassengerEntryRadius);
            checkAgainMs = now + 100;
        }
        return nearest;
    }
};

bool vehicle_button_down(InputDevice device, const XInputState pads[4],
                         const WinMmPadInfo winmm[kMaxWinMmPads]) {
    if (device == InputDevice::Pad0) return (pads[0].Gamepad.wButtons & kXInputY) != 0;
    const int index = static_cast<int>(device);
    if (device >= InputDevice::Pad1 && device <= InputDevice::Pad3) {
        return (pads[index - 1].Gamepad.wButtons & kXInputY) != 0;
    }
    if (device >= InputDevice::Joy0 && device <= InputDevice::Joy3) {
        const auto& pad = winmm[index - static_cast<int>(InputDevice::Joy0)];
        return (pad.state.dwButtons & (1u << 3)) != 0;
    }
    return false;
}

// Driving policy adapted from 4PlayersCoop v2.1.0 (vyksav, 07e2114).
constexpr std::uint64_t kDriveTaskRefreshMs = 550;
constexpr int kDriveTaskDurationMs = 1500;

bool refresh_driver_task(int previousAction, int action, std::uint64_t last, std::uint64_t now) {
    return action != previousAction || now - last >= kDriveTaskRefreshMs;
}

bool released_throttle(int previousAction, int action) {
    // TwinPort uses action 1 for its legacy coasting path.
    return (previousAction == 34 && action == 9) ||
        ((previousAction == 9 || previousAction == 34) && action == 1);
}

float step_vehicle_steer(float current, float target, float dt, bool releasedThrottle) {
    if (releasedThrottle && target == 0.0f) return 0.0f;
    const bool centering = std::fabs(target) < std::fabs(current) || target * current < 0.0f;
    const float maxDelta = (centering ? 9.0f : 2.6f) * clampf(dt, 0.001f, 0.1f);
    return current + clampf(target - current, -maxDelta, maxDelta);
}

void observe_driver_speed(CloneSlot& clone, Vec3 position, Vec3 forward, std::uint64_t now) {
    if (!finite(position) || !finite(forward) || std::hypot(forward.x, forward.y) < 0.001f) {
        clone.lastVehPosMs = 0;
        clone.lastForwardSpeed.reset();
        return;
    }
    const auto elapsed = now - clone.lastVehPosMs;
    if (!clone.lastVehPosMs || elapsed >= 500) {
        clone.lastVehPos = position;
        clone.lastVehPosMs = now;
        clone.lastMovingSampleMs = now;
        clone.lastForwardSpeed.reset();
        return;
    }
    if (elapsed < 20) return;
    const float dx = position.x - clone.lastVehPos.x;
    const float dy = position.y - clone.lastVehPos.y;
    if (std::hypot(dx, dy) >= 0.005f) {
        clone.lastForwardSpeed = (dx * forward.x + dy * forward.y) * 1000.0f / static_cast<float>(elapsed);
        clone.lastMovingSampleMs = now;
    } else if (now - clone.lastMovingSampleMs >= 120) {
        clone.lastForwardSpeed = 0.0f;
    }
    clone.lastVehPos = position;
    clone.lastVehPosMs = now;
}

bool refresh_walk_task(const CloneSlot& clone, float heading, float pace, std::uint64_t now) {
    if (!clone.wasMoving || clone.lastTaskHdgRad < 0.0f) return true;
    const auto elapsed = now - clone.lastWalkTaskMs;
    const float turn = angle_diff_rad(heading, clone.lastTaskHdgRad);
    // Each order starts the steps again, which shows as a jerk: as few as keep the player's direction. The pace
    // and the small turns go through the desired heading and pace, set at every tick.
    return (turn > 0.35f && elapsed >= 100) || (elapsed >= 250 && (turn > 0.15f ||
        std::fabs(pace - clone.lastWalkPace) > 0.80f)) || elapsed >= 900;
}

// A walk task replaces TASK_JUMP, so movement waits until the jump, vault or climb has ended.
bool jump_still_running(std::uint64_t sinceJump, bool airborne) {
    return sinceJump < 350 || (airborne && sinceJump < 2000);
}

Vec3 spot_near_player(Ref player, bool hasForward, int cloneIdx) {
    Vec3 pos = A::GET_ENTITY_COORDS(player, true);
    if (!finite(pos)) return pos;
    float fx = 1.0f, fy = 0.0f;
    if (hasForward) {
        Vec3 fwd = A::GET_ENTITY_FORWARD_VECTOR(player);
        float len = std::hypot(fwd.x, fwd.y);
        if (finite(fwd) && len > 0.001f) {
            fx = fwd.x / len;
            fy = fwd.y / len;
        }
    }
    float rx = fy, ry = -fx;
    float side = (cloneIdx == 0) ? 0.0f : ((cloneIdx == 1) ? 1.6f : -1.6f);
    pos.x += fx * 2.5f + rx * side;
    pos.y += fy * 2.5f + ry * side;
    return pos;
}

void update_hud_ready(const std::vector<CloneSlot>& clones,
                      bool camOn, const WinMmPadInfo winmm[kMaxWinMmPads]) {
    char buf[180];
    std::string devices;
    for (std::size_t slot = 0; slot < kMaxClones; ++slot) {
        if (!devices.empty()) devices += "  ";
        const auto clone = find_active_clone(clones, slot);
        char tag[32];
        const char* label = "Not created";
        if (clone != clones.end()) {
            if (g_demoEnabled && g_demoTarget == slot + 1) {
                label = "Main input";
            } else {
                const auto device = g_demoEnabled && !g_menuAvailable.load()
                    ? demo_device(slot, g_demoTarget, InputDevice::None, clones) : clone->device;
                label = device_name(device, winmm);
            }
        }
        std::snprintf(tag, sizeof(tag), "C%zu: %s", slot + 1, label);
        devices += tag;
    }
    std::snprintf(buf, sizeof(buf), "%s | %s", camOn ? "Dynamic camera" : "Co-op", devices.c_str());
    set_status(buf);
}

// Green when healthy, through amber, to red when nearly down.
shvi::ui::Color health_color(float fraction) {
    const auto mix = [](int a, int b, float t) { return static_cast<std::uint8_t>(a + (b - a) * t); };
    const float low = std::min(1.f, fraction * 2);
    const float high = std::max(0.f, fraction * 2 - 1);
    return {mix(235, 40, high), mix(38, 255, low), mix(38, 90, high), 255};
}

void append_health_bar(shvi::ui::DrawList& out, const coop_health::Gauge& gauge, float x, float y, float w, float h) {
    using Cmd = shvi::ui::DrawCmd;
    out.push_back({Cmd::Rect, x, y, w, h, {22, 34, 26, 235}, {}});
    if (gauge.fill > 0) out.push_back({Cmd::Rect, x, y, w * gauge.fill, h, health_color(gauge.fill), {}});
}

// Optional Labs fixture. Use a disposable emergency vehicle with its siren
// already activated using the game's controls.
struct AudioTestSource {
    Ref vehicle{};
    Vec3 anchor{};
    std::uint32_t model = 0;
    std::uint64_t nextSample = 0;
    bool muted = false;
    KeyEdge bindKey{0x76}; // F7
    KeyEdge muteKey{0x75}; // F6

    bool exists() const {
        return valid(vehicle) && A::DOES_ENTITY_EXIST(vehicle) && model == A::GET_ENTITY_MODEL(vehicle);
    }

    void stop() {
        if (!valid(vehicle)) return;
        if (exists()) {
            if (muted) A::SET_VEHICLE_HAS_MUTED_SIRENS(vehicle, false);
            A::SET_SIREN_WITH_NO_DRIVER(vehicle, false);
        }
        vehicle = {};
        muted = false;
        shvi::api()->log("coop audio source: released");
    }

    void tick(Ref player) {
        const bool ctrl = key_down(kVkCtrl);
        const bool bind = bindKey.pressed() && ctrl;
        const bool toggleMute = muteKey.pressed() && ctrl;
        const auto now = GetTickCount64();
        if (bind) {
            if (valid(vehicle)) {
                stop();
                return;
            }
            const auto v = A::GET_VEHICLE_PED_IS_USING(player, false);
            if (!valid(v) || !A::DOES_ENTITY_EXIST(v) ||
                !same(A::GET_PED_IN_VEHICLE_SEAT(v, -1), player) || !A::IS_VEHICLE_SIREN_AUDIO_ON(v)) {
                shvi::api()->log("coop audio source: sit in the driver seat with the siren audible before arming");
                return;
            }
            anchor = A::GET_ENTITY_COORDS(v, true);
            if (!finite(anchor)) return;
            vehicle = v;
            model = A::GET_ENTITY_MODEL(v);
            A::SET_SIREN_WITH_NO_DRIVER(vehicle, true);
            shvi::api()->log("coop audio source: armed, exit the parked car");
            nextSample = now;
        }
        if (!valid(vehicle) || (!toggleMute && now < nextSample)) return;
        if (!exists()) {
            shvi::api()->log("coop audio source: invalid vehicle, discard this block");
            stop();
            return;
        }
        const auto position = A::GET_ENTITY_COORDS(vehicle, true);
        const auto drift2 = dist_sq(anchor, position);
        if (!(drift2 <= 0.01f)) {
            shvi::api()->log("coop audio source: moved more than 0.10 m, discard this block");
            stop();
            return;
        }
        const bool driver = valid(A::GET_PED_IN_VEHICLE_SEAT(vehicle, -1));
        if (toggleMute && !driver) {
            muted = !muted;
            A::SET_VEHICLE_HAS_MUTED_SIRENS(vehicle, muted);
        }
        char line[270];
        std::snprintf(line, sizeof(line),
            "coop audio source: ms=%llu model=%08X xyz=%.3f,%.3f,%.3f drift=%.3f driver=%u mute_cmd=%u audio_on=%u",
            now, model, position.x, position.y, position.z, std::sqrt(drift2),
            static_cast<unsigned>(driver), static_cast<unsigned>(muted),
            static_cast<unsigned>(A::IS_VEHICLE_SIREN_AUDIO_ON(vehicle)));
        shvi::api()->log(line);
        nextSample = now + 250;
    }
};

void run(void*) {
    auto api = shvi::api();
    init_paths();
    set_status("Waiting for Story Mode...");

    const auto has = [api](const char* name) { return api->native_exists(shvi_engine_hash(name)); };
    char sourceMode[2]{};
    const bool audioSourceRequested =
        GetEnvironmentVariableA("TWINPORT_AUDIO_TEST_SIREN", sourceMode, sizeof(sourceMode)) == 1 &&
        sourceMode[0] == '1';
    const bool audioSourceEnabled = audioSourceRequested &&
        has("GET_VEHICLE_PED_IS_USING") && has("GET_PED_IN_VEHICLE_SEAT") &&
        has("SET_SIREN_WITH_NO_DRIVER") && has("IS_VEHICLE_SIREN_AUDIO_ON") &&
        has("SET_VEHICLE_HAS_MUTED_SIRENS");
    AudioTestSource audioSource;
    if (audioSourceRequested)
        api->log(audioSourceEnabled ? "coop audio source: Ctrl+F7 arm/release, Ctrl+F6 mute/unmute"
                                    : "coop audio source: required natives unavailable");
    const bool menuAvailable = !g_overlayDisabled && has("UI_DRAW_RECT") && has("UI_DRAW_TEXT");
    g_menuAvailable.store(menuAvailable);
    coop_menu::Menu menu;
    shvi::vi::EngineBackend menuRenderer;
    const bool canSuppressMenuControls = has("UI_DISABLE_MENU_CONTROLS");
    const auto requestPedOwner = shvi_engine_hash("VI_COOP_REQUEST_PED_OWNER");
    const bool canWaitForPedOwner = api->native_exists(requestPedOwner);
    api->log(menuAvailable ? "story_probe: F8 or RB + D-Pad Right opens the Co-op menu" :
                             "story_probe: in-game menu requires the ScriptHook overlay");
    for (const auto name : {"PLAYER_PED_ID", "GET_ENTITY_COORDS", "SET_ENTITY_COORDS",
            "GET_ENTITY_MODEL", "DOES_ENTITY_EXIST", "GET_PLAYER_INDEX", "IS_PLAYER_PLAYING",
            "DELETE_PED"}) {
        if (!has(name)) {
            api->log("story_probe: missing native");
            api->log(name);
            set_status("ERROR: falta native en ScriptHook");
            return;
        }
    }

    const bool hasForward       = has("GET_ENTITY_FORWARD_VECTOR");
    const bool hasCamCoord      = has("GET_GAMEPLAY_CAM_COORD");
    const bool hasCamFov        = has("GET_GAMEPLAY_CAM_FOV");
    const bool hasCamRot        = has("GET_GAMEPLAY_CAM_ROT");
    const bool hasFinalCamCoord = has("GET_FINAL_RENDERED_CAM_COORD");
    const bool hasFinalCamRot   = has("GET_FINAL_RENDERED_CAM_ROT");
    const bool hasGameplayView  = has("IS_GAMEPLAY_CAM_RENDERING");
    const bool hasCinematicView = has("IS_CINEMATIC_CAM_RENDERING");
    const bool hasIdleCamera    = has("IS_CINEMATIC_IDLE_CAM_RENDERING");
    const bool hasScreenFade    = has("IS_SCREEN_FADED_IN");
    const bool hasHeading       = has("SET_ENTITY_HEADING");
    const bool hasGetHeading    = has("GET_ENTITY_HEADING");
    const bool hasDesHeading    = has("SET_PED_DESIRED_HEADING");
    const bool hasDesBlend      = has("SET_PED_DESIRED_MOVE_BLEND_RATIO");
    const bool hasMoveRate      = has("SET_PED_MOVE_RATE_OVERRIDE");
    const bool hasBlockAI       = has("SET_BLOCKING_OF_NON_TEMPORARY_EVENTS");
    const bool hasKeepTask      = has("SET_PED_KEEP_TASK");
    const bool hasStand         = has("TASK_STAND_STILL");
    const bool hasClearTask     = has("CLEAR_PED_TASKS");
    const bool hasClearTaskImm  = has("CLEAR_PED_TASKS_IMMEDIATELY");
    const bool hasWalkTask      = has("TASK_GO_TO_COORD_ANY_MEANS");
    const bool hasJump          = has("TASK_JUMP");
    const bool hasInAir         = has("IS_ENTITY_IN_AIR");
    const bool hasClimbing      = has("IS_PED_CLIMBING");
    const bool hasFalling       = has("IS_PED_FALLING");
    const bool hasJumping       = has("IS_PED_JUMPING");
    const bool hasVaulting      = has("IS_PED_VAULTING");
    const bool hasMakeReload    = has("MAKE_PED_RELOAD");
    const bool hasShapeTest     = has("START_EXPENSIVE_SYNCHRONOUS_SHAPE_TEST_LOS_PROBE") && has("START_SHAPE_TEST_LOS_PROBE") &&
                                  has("GET_SHAPE_TEST_RESULT") && has("IS_ENTITY_A_PED");
    bool logCurrentLanguage = has("GET_CURRENT_LANGUAGE");
    // shortcut: map blips off for 0.4.0. BLIP_ADD_FOR_COORDS faulted inside the engine from our tick and the game hung
    // (RC1 test, 2026-12-14). Turn back on once natives run inside a game script thread, as ViceHook does.
    constexpr bool kMapBlips = false;
    const bool hasBlips         = kMapBlips && has("BLIP_ADD_FOR_COORDS") && has("_0x62918CED7CBC0752") &&
                                  has("SET_BLIP_SPRITE") && has("SET_BLIP_COORDS") &&
                                  has("REMOVE_BLIP") && has("DOES_BLIP_EXIST");
    const bool hasInVeh         = has("IS_PED_IN_ANY_VEHICLE");
    const bool hasControlPressed = has("IS_CONTROL_PRESSED");
    const bool hasGetVehUsing   = has("GET_VEHICLE_PED_IS_USING");
    const bool hasEnterVeh      = has("TASK_ENTER_VEHICLE");
    const bool hasLeaveVeh      = has("TASK_LEAVE_VEHICLE");
    const bool hasVehTempAction = has("TASK_VEHICLE_TEMP_ACTION");
    const bool hasSteerBias     = has("SET_VEHICLE_STEER_BIAS");
    const bool hasVehFwdSpeed   = has("SET_VEHICLE_FORWARD_SPEED");
    const bool hasGetSeat       = has("GET_PED_IN_VEHICLE_SEAT");
    const bool hasSeatFree      = has("IS_VEHICLE_SEAT_FREE");
    const bool hasMaxPass       = has("GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS");
    const bool hasEntering      = has("GET_VEHICLE_PED_IS_ENTERING") && has("GET_SEAT_PED_IS_TRYING_TO_ENTER");
    const bool hasIsJacking     = has("IS_PED_JACKING");
    const bool hasBeingJacked   = has("IS_PED_BEING_JACKED");
    const bool hasGetJackTarget = has("GET_JACK_TARGET");
    const bool hasGetJacker     = has("GET_PEDS_JACKER");
    char exclusiveDriverFlag[2]{};
    const bool useExclusiveDriver = has("SET_VEHICLE_EXCLUSIVE_DRIVER") &&
        SHVI_API_HAS(api, native_call_succeeded) && api->native_call_succeeded &&
        !(GetEnvironmentVariableA("TWINPORT_EXCLUSIVE_DRIVER", exclusiveDriverFlag, 2) == 1 &&
        exclusiveDriverFlag[0] == '0');
    const bool hasBoneIndex     = has("GET_ENTITY_BONE_INDEX_BY_NAME");
    const bool hasBonePos       = has("GET_WORLD_POSITION_OF_ENTITY_BONE");
    g_aimBones = hasBoneIndex && hasBonePos;
    g_writhe = has("IS_PED_IN_WRITHE");
    const bool canLockDoors     = has("GET_VEHICLE_DOOR_LOCK_STATUS") && has("SET_VEHICLE_DOORS_LOCKED");
    const bool hasRemoveVehicleWindow = has("REMOVE_VEHICLE_WINDOW");
    const bool hasVehicleSpeed = has("GET_ENTITY_SPEED");
    const bool canLockForPlayer = has("GET_VEHICLE_DOORS_LOCKED_FOR_PLAYER") &&
        has("SET_VEHICLE_DOORS_LOCKED_FOR_ALL_PLAYERS");
    const bool canBoardAsPassenger = hasInVeh && hasGetSeat && hasClearTask && hasMaxPass &&
        has("SET_PED_INTO_VEHICLE");
    // A person gone limp gets the gentle call: the title ends ragdolls on its own threads, and ending one from here
    // at the same moment crashes it (found by FasterMP, traidy2222, mods/sixm/src/limp_guard.rs at 313d983).
    const auto cancel_vehicle_entry = [hasClearTaskImm, canTellRagdoll = has("IS_PED_RAGDOLL")](Ref actor) {
        if (hasClearTaskImm && !(canTellRagdoll && A::IS_PED_RAGDOLL(actor))) A::CLEAR_PED_TASKS_IMMEDIATELY(actor, true, true);
        else A::CLEAR_PED_TASKS(actor, true, true);
    };
    const bool hasLookBehind    = has("IS_GAMEPLAY_CAM_LOOKING_BEHIND");
    const bool hasIsDead        = has("IS_ENTITY_DEAD");
    const bool hasPedDead       = has("IS_PED_DEAD_OR_DYING");
    const bool hasBeingArrested = has("IS_PED_BEING_ARRESTED");
    const bool hasResurrect     = has("RESURRECT_PED");
    const bool hasRevive        = has("REVIVE_INJURED_PED");
    const bool hasSetHealth     = has("SET_ENTITY_HEALTH");
    const bool hasGetRelGroup   = has("GET_PED_RELATIONSHIP_GROUP_HASH");
    const bool hasSetRelGroup   = has("SET_PED_RELATIONSHIP_GROUP_HASH");
    const bool hasSetRelDef     = has("SET_PED_RELATIONSHIP_GROUP_DEFAULT_HASH");
    const bool hasSetRelBetween = has("SET_RELATIONSHIP_BETWEEN_GROUPS");
    const bool hasNoFriendlyDmg = has("SET_ENTITY_CAN_BE_DAMAGED_BY_RELATIONSHIP_GROUP");
    const bool hasSetVisible    = has("SET_ENTITY_VISIBLE");
    const bool hasCoordsNoOffset = has("SET_ENTITY_COORDS_NO_OFFSET");
    const bool hasIsVisible     = has("IS_ENTITY_VISIBLE");
    const bool hasAimedEntity   = has("GET_ENTITY_PLAYER_IS_FREE_AIMING_AT") && has("IS_ENTITY_A_PED");
    const bool hasHumanPed      = has("IS_PED_HUMAN");
    const bool hasMissionCheck  = has("IS_ENTITY_A_MISSION_ENTITY");
    const bool hasMissionOwner  = has("DOES_ENTITY_BELONG_TO_THIS_SCRIPT");
    const bool hasDeletePed     = has("DELETE_PED");
    const auto removalContext = shvi_engine_hash("VI_COOP_REQUEST_PED_REMOVAL_CONTEXT");
    const bool hasRemovalContext = api->native_exists(removalContext);
    const auto dispatched = [api] {
        return SHVI_API_HAS(api, native_call_succeeded) && api->native_call_succeeded &&
            api->native_call_succeeded();
    };
    const bool hasFleeing       = has("IS_PED_FLEEING");
    const bool hasAmbientAnims  = has("SET_PED_CAN_PLAY_AMBIENT_ANIMS");
    const bool hasSecondaryTask = has("CLEAR_PED_SECONDARY_TASK");
    const bool hasGetBlockAI    = has("_GET_BLOCKING_OF_NON_TEMPORARY_EVENTS");
    const bool hasGetRelDefault = has("GET_PED_RELATIONSHIP_GROUP_DEFAULT_HASH");
    const bool hasSetCollision  = has("SET_ENTITY_COLLISION");
    const bool hasGiveWpnCol    = has("_GIVE_WEAPON_COLLECTION_TO_PED");
    const bool hasHasWeapon     = has("HAS_PED_GOT_WEAPON");
    const bool hasSetWeapon     = has("SET_CURRENT_PED_WEAPON");
    const bool hasGetCurWpn     = has("GET_CURRENT_PED_WEAPON");
    const bool hasWpnEnt        = has("GET_CURRENT_PED_WEAPON_ENTITY_INDEX");
    const bool hasWpnGroup      = has("GET_WEAPONTYPE_GROUP");
    const bool hasMaxClip       = has("GET_MAX_AMMO_IN_CLIP");
    const bool hasReload        = has("MAKE_PED_RELOAD");
    const bool hasShootBullet   = has("SHOOT_SINGLE_BULLET_BETWEEN_COORDS");
    const bool hasShootIgnore   = has("SHOOT_SINGLE_BULLET_BETWEEN_COORDS_IGNORE_ENTITY");
    const bool hasHeldWpn       = has("_GET_PED_CURRENT_HELD_WEAPON");
    const bool hasAimWalkTask   = has("TASK_GO_TO_COORD_WHILE_AIMING_AT_COORD");
    const bool hasCombatPed     = has("TASK_COMBAT_PED");
    const bool hasVehAimCoord   = has("TASK_VEHICLE_AIM_AT_COORD");
    const bool hasVehAimPed     = has("TASK_VEHICLE_AIM_AT_PED");
    const bool hasBestWpn       = has("GET_BEST_PED_WEAPON");
    const bool hasSetAmmoByType = has("SET_PED_AMMO_BY_TYPE");
    const char* driverCombatMode = std::getenv("TWINPORT_DRIVER_COMBAT");
    const bool driverCombatEnabled = (!driverCombatMode || std::strcmp(driverCombatMode, "0") != 0) && has("IS_WEAPON_A_GUN");
    const bool hasAmmoStock = hasSetAmmoByType && has("GET_PED_AMMO_TYPE_FROM_WEAPON") && has("GET_PED_AMMO_BY_TYPE");
    const bool hasHealthRead = has("GET_ENTITY_HEALTH") && has("GET_ENTITY_MAX_HEALTH");
    const bool hasRecAmmo       = has("_GET_AMMO_RECOMMENDED_TYPE_FOR_WEAPON");
    const bool hasRefill        = has("_REFILL_AMMO_IN_CURRENT_PED_WEAPON");
    const bool hasPlayerFreeAim = has("IS_PLAYER_FREE_AIMING");
    const bool hasAimCamActive  = has("IS_AIM_CAM_ACTIVE");
    const bool hasPedShooting   = has("IS_PED_SHOOTING");
    const bool hasDisableControl= has("DISABLE_CONTROL_ACTION");
    const bool hasDisableFiring = has("DISABLE_PLAYER_FIRING");
    const bool hasIsRagdoll     = has("IS_PED_RAGDOLL");
    const bool hasInMelee       = has("IS_PED_IN_MELEE_COMBAT");
    const bool hasInCombat      = has("IS_PED_IN_COMBAT");
    const NativeAimFlags aimFlags{hasForward, hasIsDead, hasInCombat, static_cast<bool>(has("GET_RELATIONSHIP_BETWEEN_PEDS")),
                                  hasHumanPed, hasShapeTest, static_cast<bool>(has("HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY")),
                                  hasPedDead};
    const bool hasApplyForce    = has("APPLY_FORCE_TO_ENTITY_CENTER_OF_MASS");
    const bool hasApplyDmg      = has("APPLY_DAMAGE_TO_PED");
    const bool hasSetCtrlVal    = has("SET_CONTROL_VALUE_NEXT_FRAME");
    const bool hasTargetMode    = has("SET_PLAYER_TARGETING_MODE");
    const bool hasScreenCoord   = has("GET_SCREEN_COORD_FROM_WORLD_COORD");
    const char* weaponWheelFlag = std::getenv("TWINPORT_P2_WEAPON_WHEEL");
    const bool weaponWheelEnabled = !(weaponWheelFlag && std::string_view(weaponWheelFlag) == "0") &&
        menuAvailable && hasScreenCoord && hasHasWeapon && hasSetWeapon &&
        SHVI_API_HAS(api, native_call_succeeded) && api->native_call_succeeded;
    const bool hasPickupObjExist= has("DOES_PICKUP_OBJECT_EXIST");
    const bool hasIsAttached    = has("IS_ENTITY_ATTACHED");
    const bool hasDeleteObj     = has("DELETE_OBJECT");
    const bool hasSetMission    = has("SET_ENTITY_AS_MISSION_ENTITY");
    const bool hasNoLongerNeed  = has("SET_ENTITY_AS_NO_LONGER_NEEDED");
    const bool hasGetPersChar   = has("VI_GET_PERSISTENT_CHARACTER");
    const bool hasCreatePers    = has("_CREATE_PERSISTENT_CHARACTER");
    const bool hasPersChar      = (hasGetPersChar || hasCreatePers) && has("_IS_PERSISTENT_CHARACTER_VALID") &&
        has("_FORCE_SPAWN_PERSCHAR") && has("_GET_PERSCHAR_PED_INDEX");
    const bool hasDespawnPers   = has("_FORCE_DESPAWN_PERSCHAR");
    const auto resolve_perschar = [&](std::uint32_t hash) -> Ref {
        if (hasGetPersChar) {
            Ref pc = A::VI_GET_PERSISTENT_CHARACTER(hash);
            if (valid(pc) && A::_IS_PERSISTENT_CHARACTER_VALID(pc)) return pc;
        }
        if (hasCreatePers) {
            Ref pc = A::_CREATE_PERSISTENT_CHARACTER(hash);
            if (valid(pc) && A::_IS_PERSISTENT_CHARACTER_VALID(pc)) return pc;
        }
        return Ref{};
    };

    CoopCamera coopCam;
    DriverOrbit driverOrbit;
    const char* driverCameraMode = std::getenv("TWINPORT_DRIVER_CAMERA");
    const bool driverCameraEnabled = !driverCameraMode || std::strcmp(driverCameraMode, "0") != 0;
    coopCam.supported = hasCamCoord && hasGameplayView && api->native_exists(kPublishCoopView);
    SecondView secondView;
    secondView.configure(api->native_exists(kPublishSecondView));

    const auto rules_path = [] {
        const auto input = coop_input::PreferencesPath();
        return input.empty() ? input : input.parent_path() / "coop-rules.ini";
    };
    coop_rules::Rules rules = coop_rules::parse(rules_path().empty() ? std::string{} : read_small_text(rules_path()));
    if (ammo_trace_enabled()) {
        char msg[100];
        std::snprintf(msg, sizeof(msg), "coop ammo: stock_natives=%u unlimited=%u debit_reason=%08X",
                      static_cast<unsigned>(hasAmmoStock), static_cast<unsigned>(rules.unlimitedAmmo), ammo_debit_reason());
        api->log(msg);
    }
    g_friendlyFire = rules.friendlyFire;
    const auto save_rules = [&] {
        const auto path = rules_path();
        if (path.empty() || !coop_input::SavePreferences(path, coop_rules::serialize(rules)))
            api->log("story_probe: co-op rules could not be saved");
    };
    coopCam.style = rules.cameraStyle;
    // The player and group whose friendly fire we switched off, to give it back when the clones leave.
    Ref ffPlayer{};
    std::uint32_t ffGroup = 0;

    auto lock_clone_ai = [&](Ref ped, Ref curPlayer, bool ambientPed = false) {
        // Disconnect borrowed city NPCs from the ambient population/traffic AI so they never
        // wander off, drive away on their own, or bail out of the protagonist's vehicle.
        // A ped the story already owns stays the story's: marking it again would hand it to us.
        if (ambientPed && hasSetMission && !(hasMissionCheck && A::IS_ENTITY_A_MISSION_ENTITY(ped)))
            A::SET_ENTITY_AS_MISSION_ENTITY(ped, true, true);
        if (hasBlockAI) A::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(ped, true);
        if (hasKeepTask) A::SET_PED_KEEP_TASK(ped, true);
        if (hasAmbientAnims) A::SET_PED_CAN_PLAY_AMBIENT_ANIMS(ped, false);
        if (hasGetRelGroup && valid(curPlayer)) {
            std::uint32_t playerRel = A::GET_PED_RELATIONSHIP_GROUP_HASH(curPlayer);
            if (playerRel != 0) {
                if (hasSetRelGroup) A::SET_PED_RELATIONSHIP_GROUP_HASH(ped, playerRel);
                if (hasSetRelDef) A::SET_PED_RELATIONSHIP_GROUP_DEFAULT_HASH(ped, playerRel);
                if (hasSetRelBetween) A::SET_RELATIONSHIP_BETWEEN_GROUPS(0, playerRel, playerRel);
                if (hasNoFriendlyDmg) {
                    A::SET_ENTITY_CAN_BE_DAMAGED_BY_RELATIONSHIP_GROUP(ped, rules.friendlyFire, playerRel);
                    A::SET_ENTITY_CAN_BE_DAMAGED_BY_RELATIONSHIP_GROUP(curPlayer, rules.friendlyFire, playerRel);
                    ffPlayer = curPlayer;
                    ffGroup = playerRel;
                }
            }
        }
    };

    std::vector<CloneSlot> clones;
    // --- The players' bags (coop_inventory.h), kept in coop-inventory.ini
    g_reloadTask = has("TASK_RELOAD_WEAPON");
    g_reloadRead = has("IS_PED_RELOADING");
    const bool hasGameTimer = has("GET_GAME_TIMER");
    g_emptyMagazine = hasAmmoStock;
    int lastGameClock = 0;
    std::vector<Ref> realTraffic;
    std::uint64_t nextCrimeMs = 0, crimeAskedMs = 0, crimeCarMs = 0;
    Ref crimeCar{};
    std::vector<std::pair<Ref, bool>> crimes;  // whom player 2 has hurt, and whether they were dead then
    std::uint64_t copySinceMs = 0, callHintUntilMs = 0, lastStartLookMs = 0;
    struct RoadCell { bool road = false; std::uint64_t askedMs = 0; };
    constexpr float kRoadCell = 5.0f;
    constexpr int kRoadReach = 24;  // squares each way: 120 m
    std::map<std::pair<int, int>, RoadCell> roads;
    int roadNext = 0;
    std::uint64_t nextTrafficMs = 0;
    std::uint64_t gameClockMs = 0, p1WheelSinceMs = 0, p1WheelUntilMs = 0;
    std::array<coop_inventory::Bag, kMaxClones> bags;
    std::array<std::uint64_t, kMaxClones> bagSyncMs{}, bagSaveMs{}, bagFreshUntilMs{};
    const auto bags_path = [] {
        const auto input = coop_input::PreferencesPath();
        return input.empty() ? input : input.parent_path() / "coop-inventory.ini";
    };
    std::map<std::string, std::string> bagLines;
    if (!bags_path().empty())
        for (const auto& [key, value] : twinport_i18n::parse(read_small_text(bags_path()))) bagLines[key] = value;
    const auto save_bag = [&](std::size_t slot) {
        auto& bag = bags[slot];
        if (bag.key.empty() || !bag.dirty) return;
        bag.dirty = false;
        bagSaveMs[slot] = now_ms();
        bagLines[bag.key] = coop_inventory::serialize(bag);
        std::string text = "# TwinPort: what players 2 to 4 carry, per character (weapon:ammunition), written by the mod\n";
        for (const auto& [key, value] : bagLines) text += key + " = " + value + "\n";
        const auto path = bags_path();
        if (path.empty() || !coop_input::SavePreferences(path, text)) api->log("story_probe: the inventory could not be saved");
    };
    const auto notify = [&](CloneSlot& c, std::string text) {
        c.notice = std::move(text);
        c.noticeUntilMs = now_ms() + 3500;
    };
    const auto ped_has = [&](const CloneSlot& c, std::uint32_t weapon) {
        return hasHasWeapon && A::HAS_PED_GOT_WEAPON(c.actor, weapon, 0, false);
    };
    // The game's own Jason or Lucia: what they carry is the player's saved game.
    const auto own_guns = [](const CloneSlot& c) { return c.borrowed || c.savedGuns; };
    // The setter raises a stock and stops at the type's maximum; with a reason of use it also lowers it.
    const auto set_stock = [&](const CloneSlot& c, std::uint32_t weapon, int rounds) {
        if (!hasAmmoStock) return;
        const std::uint32_t type = A::GET_PED_AMMO_TYPE_FROM_WEAPON(c.actor, weapon);
        if (!type) return;
        const int stock = A::GET_PED_AMMO_BY_TYPE(c.actor, type);
        if (stock != rounds) A::SET_PED_AMMO_BY_TYPE(c.actor, type, rounds, stock > rounds ? ammo_debit_reason() : 0);
    };
    const auto equip_from_bag = [&](CloneSlot& c, std::uint32_t weapon) {
        auto& bag = bags[c.slotId];
        c.pendingEquipWeapon = 0;
        c.pendingEquipUntilMs = 0;
        c.reloadStartMs = 0;
        c.reloadStage = 0;
        c.reloadUntilMs = 0;
        const bool bare = !is_firearm_weapon(weapon);
        c.away = bare;
        c.awayMs = now_ms();
        if (bare && has("_HIDE_PED_WEAPONS")) A::_HIDE_PED_WEAPONS(c.actor, 2, false);
        if (bare || ped_has(c, weapon)) {
            c.weaponIdx = bare ? -1 : 0;
            c.lastEquippedWeapon = bare ? 0 : weapon;
            if (hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, bare ? joaat("WEAPON_UNARMED") : weapon, true, 0, false, false, 4);
            bag.held = bare ? 0 : weapon;
            bag.dirty = true;
            return;
        }
        const auto* known = coop_inventory::find(weapon);
        // A loadout takes the place of all a character carries. Never on the game's own protagonist: their
        // weapons are part of the player's saved game.
        if ((own_guns(c) && !rules.realGuns) || !known || !known->loadout || !hasGiveWpnCol) {
            notify(c, trf("bag.not_this_character", "{0}: turn on Found guns for Jason and Lucia (F8, Co-op rules)", {weapon_display_name(weapon)}));
            return;
        }
        A::_GIVE_WEAPON_COLLECTION_TO_PED(c.actor, known->loadout, 0x066532DDu);
        for (auto& e : bag.weapons) e.carried = false;
        c.armed = true;
        c.weaponIdx = -1;
        c.lastEquippedWeapon = 0;
        c.pendingEquipWeapon = weapon;
        c.pendingEquipUntilMs = now_ms() + 8000;
        bag.held = weapon;
        bag.dirty = true;
        notify(c, trf("bag.drawing", "{0}...", {weapon_display_name(weapon)}));
    };
    // Twice a second: what the character really holds into the bag, and the bag's ammunition into a weapon that
    // has just come into their hands.
    const auto sync_bag = [&](CloneSlot& c, bool realAmmo) {
        const auto now = now_ms();
        if (c.slotId >= bags.size() || now - bagSyncMs[c.slotId] < 500) return;
        bagSyncMs[c.slotId] = now;
        auto& bag = bags[c.slotId];
        const Ref p1 = A::PLAYER_PED_ID();
        const auto model = c.independentModel ? c.independentModel : trainer::ModelOf(p1);
        const std::string key = "p" + std::to_string(c.slotId + 2) + "." +
            (c.usesNpcAppearance ? "guest" : model == kModelJason ? "jason" : model == kModelLucia ? "lucia" : "guest");
        static std::array<Ref, kMaxClones> bagActor{};
        if (bag.key != key) {
            save_bag(c.slotId);
            const auto line = bagLines.find(key);
            bag = coop_inventory::parse(key, line == bagLines.end() ? std::string{} : line->second);
            // Nothing kept for this character yet: the weapons they start with are theirs.
            bagFreshUntilMs[c.slotId] = bag.weapons.empty() ? now + 10000 : 0;
            bagActor[c.slotId] = {};
        }
        if (!same(bagActor[c.slotId], c.actor)) {
            bagActor[c.slotId] = c.actor;
            for (auto& e : bag.weapons) e.carried = false;
            if (bag.held && !own_guns(c)) equip_from_bag(c, bag.held);
        }
        for (const auto& w : coop_inventory::kWeapons) {
            auto* e = bag.entry(w.hash);
            if (!ped_has(c, w.hash)) {
                if (e) e->carried = false;
                continue;
            }
            const std::uint32_t type = hasAmmoStock && w.kind != coop_inventory::Kind::Melee
                ? A::GET_PED_AMMO_TYPE_FROM_WEAPON(c.actor, w.hash) : 0;
            const int stock = type ? std::max(0, A::GET_PED_AMMO_BY_TYPE(c.actor, type)) : 0;
            if (!e) {
                // What a loadout brings along is not theirs, but for the first one and the menu's choices.
                const bool theirs = own_guns(c) || now < bagFreshUntilMs[c.slotId] ||
                    std::find(c.extraWeapons.begin(), c.extraWeapons.end(), w.hash) != c.extraWeapons.end();
                if (!theirs) continue;
                bag.add(w.hash, stock);
                bag.entry(w.hash)->carried = true;
            } else if (!e->carried) {
                e->carried = true;
                if (own_guns(c) && !rules.realGuns) e->ammo = stock;  // the game keeps its own count for its own protagonist
                else if (type && realAmmo) set_stock(c, w.hash, e->ammo);
            } else if (type && realAmmo && e->ammo != stock) {
                e->ammo = std::min(stock, coop_inventory::kMaxAmmo);
                bag.dirty = true;
            }
        }
        const std::uint32_t cur = clone_current_weapon(c.actor, hasGetCurWpn, hasHeldWpn);
        if (c.away) {
            // Something drew it again (a loadout still arriving, the game's own idea): put away once more.
            if (cur && now - c.awayMs > 1500) {
                c.awayMs = now;
                if (has("_HIDE_PED_WEAPONS")) A::_HIDE_PED_WEAPONS(c.actor, 2, false);
                if (hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, bare_hands(), true, 0, false, false, 4);
            }
        } else if (now >= c.pendingEquipUntilMs && cur != bag.held && (!cur || bag.entry(cur))) {
            bag.held = cur;
            bag.dirty = true;
        }
        if (bag.dirty && now - bagSaveMs[c.slotId] >= 3000) save_bag(c.slotId);
    };
    // A weapon found: into the bag, or the nearest thing to it a loadout can bring.
    const auto stash_weapon = [&](CloneSlot& c, std::uint32_t found, bool realAmmo) {
        const auto* known = coop_inventory::find(found);
        if (!known) return false;
        if (!ped_has(c, found) && (!own_guns(c) || rules.realGuns)) known = coop_inventory::bringable(found);
        if (!known) return false;
        using coop_inventory::Kind;
        const int rounds = known->kind == Kind::Melee ? 0 : known->kind == Kind::Sniper ? 10 :
            known->kind == Kind::Shotgun ? 12 : known->kind == Kind::Pistol ? 24 : 45;
        auto& bag = bags[c.slotId];
        const bool fresh = bag.add(known->hash, rounds);
        auto* e = bag.entry(known->hash);
        if (e->carried && realAmmo && rounds) set_stock(c, known->hash, e->ammo);
        const std::string name = weapon_display_name(known->hash);
        notify(c, fresh || !rounds ? trf("bag.picked_up", "Picked up {0}", {name})
                                   : trf("bag.ammo", "{0}: +{1} rounds", {name, std::to_string(rounds)}));
        api->log(("story_probe: player " + std::to_string(c.slotId + 2) + " picked up " + name).c_str());
        equip_from_bag(c, known->hash);  // into the hands, as player 1's
        notify(c, trf("bag.picked_up", "Picked up {0}", {name}));
        return true;
    };
    const auto use_first_aid = [&](CloneSlot& c) {
        auto& bag = bags[c.slotId];
        if (bag.firstAid <= 0 || !hasSetHealth || !hasHealthRead) return;
        const int most = A::GET_ENTITY_MAX_HEALTH(c.actor, false);
        if (most <= 0 || A::GET_ENTITY_HEALTH(c.actor) >= most) {
            notify(c, tr("bag.health_full", "Health is already full"));
            return;
        }
        A::SET_ENTITY_HEALTH(c.actor, most, Ref{}, false, false);
        --bag.firstAid;
        bag.dirty = true;
        notify(c, tr("bag.healed", "First aid kit used"));
    };
    // An item whose kind the game does not tell: it heals a hurt player, else it is a kit for later; and some
    // ammunition for the gun in hand.
    const auto take_item = [&](CloneSlot& c, bool realAmmo) {
        auto& bag = bags[c.slotId];
        const int most = hasHealthRead ? A::GET_ENTITY_MAX_HEALTH(c.actor, false) : 0;
        std::string text = tr("bag.item", "Picked up supplies");
        if (most > 0 && hasSetHealth && A::GET_ENTITY_HEALTH(c.actor) < most * 9 / 10) {
            A::SET_ENTITY_HEALTH(c.actor, most, Ref{}, false, false);
        } else if (bag.firstAid < coop_inventory::kMaxFirstAid) {
            ++bag.firstAid;
            bag.dirty = true;
            text = tr("bag.first_aid", "Picked up a first aid kit");
        }
        auto* e = bag.entry(clone_current_weapon(c.actor, hasGetCurWpn, hasHeldWpn));
        const auto* known = e ? coop_inventory::find(e->weapon) : nullptr;
        if (known && known->kind != coop_inventory::Kind::Melee) {
            bag.add(e->weapon, 20);
            if (e->carried && realAmmo) set_stock(c, e->weapon, e->ammo);
        }
        notify(c, text);
    };
    // The weapon of someone who has fallen: what they held is remembered while they stood, as it is no longer
    // theirs once dropped.
    // A gun on the ground is an object whose model says nothing to us, and the game has no way (none known) to ask
    // which weapon it is. So every gun seen in somebody's hands teaches its model, kept in coop-weapon-models.ini.
    std::map<std::uint64_t, std::uint32_t> gunModels;
    std::map<std::uint64_t, std::pair<std::uint32_t, int>> gunSeen;
    const auto gun_models_path = [] {
        const auto input = coop_input::PreferencesPath();
        return input.empty() ? input : input.parent_path() / "coop-weapon-models.ini";
    };
    if (!gun_models_path().empty())
        for (const auto& [key, value] : twinport_i18n::parse(read_small_text(gun_models_path()))) {
            const auto weapon = static_cast<std::uint32_t>(std::strtoul(value.c_str(), nullptr, 16));
            if (coop_inventory::find(weapon)) gunModels[std::strtoull(key.c_str(), nullptr, 16)] = weapon;
        }
    const auto keep_gun_model = [&](std::uint64_t model, std::uint32_t weapon) {
        if (!model || !coop_inventory::find(weapon) || gunModels.count(model)) return;
        gunModels[model] = weapon;
        std::string text = "# TwinPort: the model of each gun seen in someone's hands, to know it on the ground\n";
        for (const auto& [m, w] : gunModels) {
            char line[48];
            std::snprintf(line, sizeof(line), "%016llX = %08X\n", static_cast<unsigned long long>(m), w);
            text += line;
        }
        if (!gun_models_path().empty()) coop_input::SavePreferences(gun_models_path(), text);
        api->log(("story_probe: learned the model of " + std::string(weapon_display_name(weapon))).c_str());
    };
    const bool hasGunEntity = has("GET_CURRENT_PED_WEAPON_ENTITY_INDEX");
    const auto learn_gun = [&](Ref ped, std::uint32_t weapon) {
        if (!hasGunEntity || !coop_inventory::find(weapon)) return;
        const Ref gun = A::GET_CURRENT_PED_WEAPON_ENTITY_INDEX(ped, 0);
        if (!valid(gun) || !A::DOES_ENTITY_EXIST(gun)) return;
        const std::uint64_t model = trainer::ModelOf(gun);
        if (gunModels.count(model)) return;
        // Seen three times with the same weapon: a change of weapon shows the old gun for an instant.
        auto& seen = gunSeen[model];
        if (seen.first != weapon) seen = {weapon, 0};
        if (++seen.second >= 3) keep_gun_model(model, weapon);
    };
    struct Armed { Ref ped; std::uint32_t weapon; std::uint64_t seenMs; bool taken; };
    std::vector<Armed> armedPeds;
    std::uint64_t armedLookMs = 0;
    const auto remember_armed = [&](Vec3 around) {
        const auto now = now_ms();
        if (now - armedLookMs < 1000 || !finite(around)) return;
        armedLookMs = now;
        const Ref p1 = A::PLAYER_PED_ID();
        if (valid(p1)) learn_gun(p1, clone_current_weapon(p1, hasGetCurWpn, hasHeldWpn));
        armedPeds.erase(std::remove_if(armedPeds.begin(), armedPeds.end(), [&](const Armed& a) {
            return now - a.seenMs > 60000 || !A::DOES_ENTITY_EXIST(a.ped);
        }), armedPeds.end());
        for (const Ref ped : world_peds()) {
            if (!valid(ped) || same(ped, p1) || is_teammate(ped, p1, clones) || !A::DOES_ENTITY_EXIST(ped)) continue;
            const Vec3 at = A::GET_ENTITY_COORDS(ped, true);
            if (!finite(at) || dist_sq(at, around) > 45.0f * 45.0f || (hasIsDead && A::IS_ENTITY_DEAD(ped))) continue;
            const std::uint32_t weapon = clone_current_weapon(ped, hasGetCurWpn, hasHeldWpn);
            if (!coop_inventory::find(weapon)) continue;
            learn_gun(ped, weapon);
            const auto known = std::find_if(armedPeds.begin(), armedPeds.end(), [&](const Armed& a) { return same(a.ped, ped); });
            if (known != armedPeds.end()) known->weapon = weapon, known->seenMs = now;
            else if (armedPeds.size() < 64) armedPeds.push_back({ped, weapon, now, false});
        }
    };
    // What player 1 has just let go of: a weapon gone from what they carry, and where they stood.
    struct Dropped { std::uint32_t weapon; Vec3 at; std::uint64_t ms; };
    std::vector<Dropped> dropped;
    std::vector<std::uint32_t> p1Weapons;
    Ref p1WeaponsOf{};
    std::uint64_t p1WeaponsMs = 0;
    const auto watch_drops = [&](Ref p1, bool calm) {
        const auto now = now_ms();
        if (now - p1WeaponsMs < 400 || !valid(p1) || !hasHasWeapon) return;
        p1WeaponsMs = now;
        std::vector<std::uint32_t> has_;
        for (const auto& w : coop_inventory::kWeapons)
            if (A::HAS_PED_GOT_WEAPON(p1, w.hash, 0, false)) has_.push_back(w.hash);
        const auto in = [](const std::vector<std::uint32_t>& list, std::uint32_t w) { return std::find(list.begin(), list.end(), w) != list.end(); };
        dropped.erase(std::remove_if(dropped.begin(), dropped.end(), [&](const Dropped& d) {
            return now - d.ms > 180000 || (in(has_, d.weapon) && !in(p1Weapons, d.weapon));  // taken back
        }), dropped.end());
        if (calm && same(p1, p1WeaponsOf)) {
            std::vector<std::uint32_t> gone;
            for (const auto w : p1Weapons)
                if (!in(has_, w)) gone.push_back(w);
            const Vec3 at = A::GET_ENTITY_COORDS(p1, true);
            // All at once is the story taking them away, not a drop.
            if (gone.size() <= 2 && finite(at))
                for (const auto w : gone) dropped.push_back({w, at, now});
        }
        p1Weapons = std::move(has_);
        p1WeaponsOf = p1;
    };
    // --- What player 2 can take or open, and the line that says so.
    // The game's own search round a point. Its list of all objects cannot be walked: 5500 in a city, of which only
    // the first 128 could be read without emptying its store of references, so nothing on the ground was ever found.
    Trial tryNear{"nearby-items"};
    const bool hasNearSearch = has("_GET_ENTITIES_NEAR_POINT") && has("CREATE_ITEMSET") && has("DESTROY_ITEMSET") &&
        has("IS_ITEMSET_VALID") && has("GET_ITEMSET_SIZE") && has("GET_INDEXED_ITEM_IN_ITEMSET") && has("_GET_ENTITY_FROM_ITEM");
    int nearType = 3, nearEmpty = 0;  // 3: objects; the other numbers if that one never finds any
    const auto objects_near = [&](Vec3 at, float radius) {
        std::vector<Ref> found;
        if (!hasNearSearch || !finite(at) || !tryNear.allowed()) return found;
        tryNear.begin(now_ms());
        const auto set = A::CREATE_ITEMSET(true);
        if (!A::IS_ITEMSET_VALID(set)) return found;
        A::_GET_ENTITIES_NEAR_POINT(at, nearEmpty >= 0 ? 12.0f : radius, set, nearType);  // wide until it has worked once
        const int count = std::clamp(static_cast<int>(A::GET_ITEMSET_SIZE(set)), 0, 48);
        for (int k = 0; k < count; ++k) {
            const Ref e = A::_GET_ENTITY_FROM_ITEM(A::GET_INDEXED_ITEM_IN_ITEMSET(k, set));
            if (!valid(e) || !A::DOES_ENTITY_EXIST(e) || A::IS_ENTITY_A_PED(e) || (has("IS_ENTITY_A_VEHICLE") && A::IS_ENTITY_A_VEHICLE(e))) continue;
            found.push_back(e);
        }
        A::DESTROY_ITEMSET(set);
        if (!found.empty()) {
            if (nearEmpty >= 0) {
                char line[120];
                std::snprintf(line, sizeof(line), "story_probe: search round a point works (type %d, %zu objects)", nearType, found.size());
                api->log(line);
            }
            nearEmpty = -1;
        } else if (nearEmpty >= 0 && ++nearEmpty >= 40) {
            static constexpr int kTypes[] = {3, 4, 0, 8, 1, 2, -1};
            static std::size_t type = 0;
            nearEmpty = 0;
            type = (type + 1) % std::size(kTypes);
            nearType = kTypes[type];
        }
        return found;
    };
    struct Near {
        enum class What { None, Gun, Item, Trunk, Body } what = What::None;
        std::uint32_t weapon = 0;
        Ref object{}, ped{}, vehicle{};
        int drop = -1;
        std::uint64_t ms = 0;
    };
    std::array<Near, kMaxClones> nears;
    std::vector<Ref> searched;
    const bool hasDoorOpen = has("SET_VEHICLE_DOOR_OPEN"), hasDoorShut = has("SET_VEHICLE_DOOR_SHUT");
    // Behind a standing car, by its own axes: x across, y ahead.
    const auto at_trunk = [&](Ref vehicle, Vec3 at) {
        if (!valid(vehicle) || !A::DOES_ENTITY_EXIST(vehicle) || !has("GET_OFFSET_FROM_ENTITY_GIVEN_WORLD_COORDS")) return false;
        const Vec3 o = A::GET_OFFSET_FROM_ENTITY_GIVEN_WORLD_COORDS(vehicle, at);
        return finite(o) && std::fabs(o.x) < 1.4f && o.y < -1.6f && o.y > -4.6f && std::fabs(o.z) < 2.0f;
    };
    const auto look_around = [&](CloneSlot& c, Vec3 at) -> Near& {
        auto& near_ = nears[c.slotId];
        const auto now = now_ms();
        if (now - near_.ms < 300) return near_;
        near_ = {};
        near_.ms = now;
        if (!finite(at)) return near_;
        using What = Near::What;
        float best = 2.4f * 2.4f;
        for (const Ref obj : objects_near(at, 2.6f)) {
            if (hasIsAttached && A::IS_ENTITY_ATTACHED(obj)) continue;
            const Vec3 op = A::GET_ENTITY_COORDS(obj, true);
            if (!finite(op) || std::fabs(op.z - at.z) > 1.8f) continue;
            const float d = (op.x - at.x) * (op.x - at.x) + (op.y - at.y) * (op.y - at.y);
            const std::uint64_t model = trainer::ModelOf(obj);
            const auto known = gunModels.find(model);
            std::uint32_t weapon = known != gunModels.end() ? known->second : 0;
            if (!weapon && !(hasPickupObjExist && A::DOES_PICKUP_OBJECT_EXIST(obj))) continue;
            int drop = -1;
            for (std::size_t i = 0; i < dropped.size(); ++i)
                if (dist_sq(dropped[i].at, op) < 5.0f * 5.0f && (!weapon || dropped[i].weapon == weapon)) drop = static_cast<int>(i);
            if (!weapon && drop >= 0) weapon = dropped[static_cast<std::size_t>(drop)].weapon;
            Ref owner{};
            for (const auto& a : armedPeds) {
                if (a.taken || (weapon && a.weapon != weapon) || !A::DOES_ENTITY_EXIST(a.ped) || !hasIsDead || !A::IS_ENTITY_DEAD(a.ped)) continue;
                const Vec3 where = A::GET_ENTITY_COORDS(a.ped, true);
                if (finite(where) && dist_sq(where, op) < 6.0f * 6.0f) { weapon = a.weapon; owner = a.ped; break; }
            }
            // A gun before anything else that lies there.
            if (near_.what == What::Gun && !weapon) continue;
            if (d >= best && !(weapon && near_.what == What::Item)) continue;
            best = d;
            near_.what = weapon ? What::Gun : What::Item;
            near_.weapon = weapon, near_.object = obj, near_.drop = drop, near_.ped = owner;
        }
        if (near_.what == What::Gun) return near_;
        for (std::size_t i = 0; i < dropped.size(); ++i)
            if (dist_sq(dropped[i].at, at) < 2.4f * 2.4f) {
                near_.what = What::Gun, near_.weapon = dropped[i].weapon, near_.drop = static_cast<int>(i), near_.object = {};
                return near_;
            }
        for (const auto& a : armedPeds) {
            if (a.taken || !A::DOES_ENTITY_EXIST(a.ped) || !hasIsDead || !A::IS_ENTITY_DEAD(a.ped)) continue;
            const Vec3 where = A::GET_ENTITY_COORDS(a.ped, true);
            if (!finite(where) || dist_sq(where, at) > 2.4f * 2.4f) continue;
            near_.what = What::Gun, near_.weapon = a.weapon, near_.ped = a.ped, near_.object = {};
            return near_;
        }
        if (near_.what != What::None) return near_;
        if (hasDoorOpen && !c.trunkOpen) {
            std::vector<Ref> vehs(256);
            const int n = shvi::world_get_all(SHVI_ENTITY_VEHICLE, vehs.data(), static_cast<int>(vehs.size()));
            for (int k = 0; k < n && k < static_cast<int>(vehs.size()); ++k) {
                if (!valid(vehs[k]) || !A::DOES_ENTITY_EXIST(vehs[k])) continue;
                const Vec3 where = A::GET_ENTITY_COORDS(vehs[k], true);
                if (!finite(where) || dist_sq(where, at) > 5.5f * 5.5f || !at_trunk(vehs[k], at)) continue;
                if (hasVehicleSpeed && A::GET_ENTITY_SPEED(vehs[k]) > 1.0f) continue;
                if (has("GET_NUMBER_OF_VEHICLE_DOORS") && A::GET_NUMBER_OF_VEHICLE_DOORS(vehs[k]) < 3) continue;
                near_.what = What::Trunk, near_.vehicle = vehs[k];
                return near_;
            }
        }
        const Ref p1 = A::PLAYER_PED_ID();
        for (const Ref ped : world_peds()) {
            if (!valid(ped) || same(ped, p1) || is_teammate(ped, p1, clones) || !A::DOES_ENTITY_EXIST(ped)) continue;
            const Vec3 where = A::GET_ENTITY_COORDS(ped, true);
            if (!finite(where) || dist_sq(where, at) > 2.0f * 2.0f || !hasIsDead || !A::IS_ENTITY_DEAD(ped)) continue;
            if (std::any_of(searched.begin(), searched.end(), [&](Ref o) { return same(o, ped); })) continue;
            near_.what = What::Body, near_.ped = ped;
            return near_;
        }
        return near_;
    };
    const auto prompt_text = [&](const CloneSlot& c) -> std::string {
        const auto& near_ = nears[c.slotId];
        if (now_ms() - near_.ms > 900) return {};
        switch (near_.what) {
            case Near::What::Gun: return trf("prompt.pick_up", "Pick up {0}", {weapon_display_name(near_.weapon)});
            case Near::What::Item: return tr("prompt.item", "Pick up");
            case Near::What::Trunk: return tr("prompt.trunk", "Open trunk");
            case Near::What::Body: return tr("prompt.search", "Search");
            default: return {};
        }
    };
    // May this weapon be given? The real Jason or Lucia would lose their own guns, in the saved game too: that is
    // the player's to say, by a second press.
    const auto may_take = [&](CloneSlot& c, std::uint32_t weapon) {
        if (!own_guns(c) || rules.realGuns || ped_has(c, weapon)) return true;
        const auto now = now_ms();
        if (c.askedGun == weapon && now < c.askedUntilMs) {
            rules.realGuns = true;
            save_rules();
            return true;
        }
        c.askedGun = weapon;
        c.askedUntilMs = now + 7000;
        notify(c, tr("bag.replaces", "Press again: it REPLACES their own guns, in your save too"));
        c.noticeUntilMs = c.askedUntilMs;
        return false;
    };
    // `pickUp`: what lies there (LB / L1); else what is opened or searched (Y / Triangle), as the game has it.
    const auto take_nearby = [&](CloneSlot& c, Vec3 at, bool realAmmo, bool share, Vec3 p1At, bool pickUp) {
        nears[c.slotId].ms = 0;
        const Near near_ = look_around(c, at);
        using What = Near::What;
        if (near_.what == What::None) return false;
        if (pickUp != (near_.what == What::Gun || near_.what == What::Item)) return false;
        if (near_.what == What::Trunk) {
            A::SET_VEHICLE_DOOR_OPEN(near_.vehicle, 5, false, false);
            c.trunkOpen = true;
            c.trunk = near_.vehicle;
            c.weaponWheel = {};
            nears[c.slotId] = {};
            return true;
        }
        if (near_.what == What::Gun && !may_take(c, near_.weapon)) return true;
        if (near_.what == What::Gun && valid(near_.object)) keep_gun_model(trainer::ModelOf(near_.object), near_.weapon);
        if (valid(near_.object) && A::DOES_ENTITY_EXIST(near_.object)) {
            if (share && near_.what == What::Item && finite(p1At)) {
                // To player 1 as well: the game gives it to them there.
                A::SET_ENTITY_COORDS(near_.object, p1At, false, false, false, false, -1.0f);
            } else {
                if (hasSetMission) A::SET_ENTITY_AS_MISSION_ENTITY(near_.object, true, true);
                if (hasDeleteObj) {
                    Ref gone = near_.object;
                    A::DELETE_OBJECT(shvi_p2u(&gone));
                } else {
                    if (hasSetVisible) A::SET_ENTITY_VISIBLE(near_.object, false);
                    A::SET_ENTITY_COORDS(near_.object, Vec3{at.x, at.y, at.z - 50.0f}, false, false, false, false, -1.0f);
                }
            }
        }
        if (near_.drop >= 0 && near_.drop < static_cast<int>(dropped.size())) dropped.erase(dropped.begin() + near_.drop);
        for (auto& a : armedPeds)
            if (valid(near_.ped) && same(a.ped, near_.ped)) a.taken = true;
        if (near_.what == What::Body) {
            if (searched.size() >= 64) searched.erase(searched.begin());
            searched.push_back(near_.ped);
        }
        nears[c.slotId] = {};
        if (near_.what == What::Gun) stash_weapon(c, near_.weapon, realAmmo);
        else take_item(c, realAmmo);
        return true;
    };
    // The trunk. The game keeps its own to player 1 and tells nobody what is in it; but every gun player 1 has
    // ever been seen with was taken from it or goes back to it: those are kept here (coop-trunk.ini).
    std::vector<std::uint32_t> trunkGuns;
    const auto trunk_path = [] {
        const auto input = coop_input::PreferencesPath();
        return input.empty() ? input : input.parent_path() / "coop-trunk.ini";
    };
    if (!trunk_path().empty())
        for (const auto& [key, value] : twinport_i18n::parse(read_small_text(trunk_path()))) {
            const auto weapon = static_cast<std::uint32_t>(std::strtoul(key.c_str(), nullptr, 16));
            if (coop_inventory::find(weapon)) trunkGuns.push_back(weapon);
        }
    std::uint64_t trunkLookMs = 0;
    const auto remember_trunk = [&](Ref p1, bool calm) {
        const auto now = now_ms();
        if (now - trunkLookMs < 1000 || !calm || !hasHasWeapon || !valid(p1)) return;
        trunkLookMs = now;
        bool more = false;
        for (const auto& w : coop_inventory::kWeapons) {
            if (std::find(trunkGuns.begin(), trunkGuns.end(), w.hash) != trunkGuns.end()) continue;
            // What they carry, and, asked the other ways the game has, what else is theirs.
            if (!A::HAS_PED_GOT_WEAPON(p1, w.hash, 0, false) && !A::HAS_PED_GOT_WEAPON(p1, w.hash, 0, true) &&
                !A::HAS_PED_GOT_WEAPON(p1, w.hash, 1, false)) continue;
            trunkGuns.push_back(w.hash);
            more = true;
            api->log(("story_probe: the trunk now has " + std::string(w.name)).c_str());
        }
        if (!more || trunk_path().empty()) return;
        std::string text = "# TwinPort: the guns player 1 has been seen with, which player 2 finds in car trunks\n";
        for (const auto weapon : trunkGuns) {
            char line[80];
            std::snprintf(line, sizeof(line), "%08X = %s\n", weapon, weapon_display_name(weapon));
            text += line;
        }
        coop_input::SavePreferences(trunk_path(), text);
    };
    const auto trunk_wheel = [&](CloneSlot& c) {
        auto& wheel = c.weaponWheel;
        wheel = {};
        wheel.open = true;
        const auto put = [&](std::uint32_t weapon) {
            const auto* known = coop_inventory::find(weapon);
            if (!known) return;
            auto& list = wheel.weapons[static_cast<std::size_t>(known->kind)];
            if (std::find(list.begin(), list.end(), weapon) == list.end()) list.push_back(weapon);
        };
        for (const auto weapon : trunkGuns) put(weapon);
        for (const auto& bag : bags)
            for (const auto& e : bag.weapons) put(e.weapon);
        for (std::size_t i = 0; i < wheel.weapons.size() && wheel.slot < 0; ++i)
            if (!wheel.weapons[i].empty()) wheel.slot = static_cast<int>(i);
        if (wheel.slot < 0) notify(c, tr("trunk.empty", "The trunk is empty"));
    };
    // Every gun in turn, from one kind to the next.
    const auto trunk_step = [](WeaponWheel& wheel, int by) {
        if (wheel.slot < 0) return;
        const int kinds = static_cast<int>(wheel.weapons.size());
        const int next = wheel.shown[wheel.slot] + by;
        if (next >= 0 && next < static_cast<int>(wheel.weapons[wheel.slot].size())) {
            wheel.shown[wheel.slot] = next;
            return;
        }
        for (int k = 1; k <= kinds; ++k) {
            const int slot = ((wheel.slot + by * k) % kinds + kinds) % kinds;
            if (wheel.weapons[slot].empty()) continue;
            wheel.slot = slot;
            wheel.shown[slot] = by > 0 ? 0 : static_cast<int>(wheel.weapons[slot].size()) - 1;
            return;
        }
    };
    const auto shut_trunk = [&](CloneSlot& c) {
        if (!c.trunkOpen) return;
        c.trunkOpen = false;
        c.weaponWheel = {};
        if (hasDoorShut && valid(c.trunk) && A::DOES_ENTITY_EXIST(c.trunk)) A::SET_VEHICLE_DOOR_SHUT(c.trunk, 5, false);
        c.trunk = {};
    };
    const auto update_trunk = [&](CloneSlot& c, CloneInput& in, Vec3 at, bool possible, bool realAmmo) {
        if (!possible || !finite(at) || !at_trunk(c.trunk, at) || in.interactPressed || in.jumpPressed || in.aim) {
            shut_trunk(c);
            in.interactPressed = in.weaponCyclePressed = in.vehTogglePressed = false;
            return;
        }
        auto& wheel = c.weaponWheel;
        if (!wheel.open) trunk_wheel(c);
        if (std::hypot(in.aimRight, in.aimUp) >= 0.60f) {
            const int slot = coop_wheel::slot_at(in.aimRight, in.aimUp);
            if (!wheel.weapons[static_cast<std::size_t>(slot)].empty()) wheel.slot = slot;
        }
        const auto pushed = [&](std::uint16_t bit) { return (in.pad & bit) && !(c.padBefore & bit); };
        if (in.reloadPressed || pushed(0x0008) || pushed(0x0002)) trunk_step(wheel, 1);
        else if (in.weaponCyclePressed || pushed(0x0004) || pushed(0x0001)) trunk_step(wheel, -1);
        const std::uint32_t chosen = wheel.selected();
        if (in.vehTogglePressed && chosen && may_take(c, chosen)) {
            shut_trunk(c);
            stash_weapon(c, chosen, realAmmo);
        }
        in.aimRight = in.aimUp = 0;
        in.fire = in.reloadPressed = in.interactPressed = in.weaponCyclePressed = in.vehTogglePressed = false;
    };
    // A short press of the weapon button, as the game's: puts the weapon away, or takes the last one out.
    const auto toggle_holster = [&](CloneSlot& c) {
        auto& bag = bags[c.slotId];
        const std::uint32_t cur = clone_current_weapon(c.actor, hasGetCurWpn, hasHeldWpn);
        if (is_firearm_weapon(cur) && !c.away) {
            c.holstered = cur;
            equip_from_bag(c, 0);
            return true;
        }
        const auto can = [&](std::uint32_t w) {
            const auto* known = coop_inventory::find(w);
            return w && (ped_has(c, w) || ((!own_guns(c) || rules.realGuns) && known && known->loadout && bag.entry(w)));
        };
        std::uint32_t next = can(c.holstered) ? c.holstered : 0;
        for (const auto& e : bag.weapons)
            if (!next && e.carried) next = e.weapon;
        if (!next) return false;
        equip_from_bag(c, next);
        return true;
    };
    // A blow at whoever stands in front: the game's own fight, with bare hands or a melee weapon, kept to one blow
    // at a time by the player's presses.
    const auto strike = [&](CloneSlot& c, Vec3 at, float dx, float dy, Ref p1) {
        const auto now = now_ms();
        const Ref foe = find_combat_target(c.actor, at, dx, dy, 2.8f, p1, clones, hasIsDead, {}, true, g_friendlyFire);
        if (!valid(foe) || !has("TASK_COMBAT_PED")) return false;
        const std::uint32_t cur = clone_current_weapon(c.actor, hasGetCurWpn, hasHeldWpn);
        const auto* known = coop_inventory::find(cur);
        if (is_firearm_weapon(cur) && !(known && known->kind == coop_inventory::Kind::Melee)) {
            if (!c.meleeBack) c.meleeBack = cur;
            if (hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, bare_hands(), true, 0, false, false, 4);
        }
        if (now >= c.meleeUntilMs) A::TASK_COMBAT_PED(c.actor, foe, 0, 0, 0, 0);
        c.meleeUntilMs = now + 1100;
        c.wasMoving = c.wasAiming = false;
        return true;
    };

    // --- Straight walking. TASK_GO_TO_COORD_ANY_MEANS finds its own way round what it takes for an obstacle, as if
    // walls stood there. The straight walk exists only from an entity that stays put: any object of the scenery.
    Ref walkAnchor{};
    Vec3 walkAnchorAt{};
    std::uint64_t walkAnchorMs = 0;
    const bool hasStraight = has("TASK_GO_STRAIGHT_TO_COORD_RELATIVE_TO_ENTITY") && has("GET_OFFSET_FROM_ENTITY_GIVEN_WORLD_COORDS");
    const auto walk_anchor = [&](Vec3 near_) {
        const auto now = now_ms();
        if (valid(walkAnchor) && A::DOES_ENTITY_EXIST(walkAnchor)) {
            const Vec3 at = A::GET_ENTITY_COORDS(walkAnchor, true);
            if (finite(at) && dist_sq(at, walkAnchorAt) < 0.01f && dist_sq(at, near_) < 600.0f * 600.0f) return true;
        }
        walkAnchor = {};
        if (now - walkAnchorMs < 1000) return false;
        walkAnchorMs = now;
        std::vector<Ref> objects(128);
        const int n = shvi::world_get_all(SHVI_ENTITY_OBJECT, objects.data(), static_cast<int>(objects.size()));
        float best = 600.0f * 600.0f;
        for (int k = 0; k < n && k < static_cast<int>(objects.size()); ++k) {
            if (!valid(objects[k]) || !A::DOES_ENTITY_EXIST(objects[k]) || (hasIsAttached && A::IS_ENTITY_ATTACHED(objects[k]))) continue;
            const Vec3 at = A::GET_ENTITY_COORDS(objects[k], true);
            if (!finite(at) || (hasVehicleSpeed && A::GET_ENTITY_SPEED(objects[k]) > 0.01f)) continue;
            const float d = dist_sq(at, near_);
            if (d < best) best = d, walkAnchor = objects[k], walkAnchorAt = at;
        }
        return valid(walkAnchor);
    };
    // Tried on the first steps: kept only if the player does move with it.
    int straightWalk = 0;  // 0 being tried, 1 works, -1 does not
    std::uint64_t straightSinceMs = 0;
    Vec3 straightFrom{};
    const auto walk_straight = [&](CloneSlot& c, Vec3 at, Vec3 dest, float pace) {
        if (!hasStraight || straightWalk < 0 || !walk_anchor(at)) return false;
        const Vec3 offset = A::GET_OFFSET_FROM_ENTITY_GIVEN_WORLD_COORDS(walkAnchor, dest);
        if (!finite(offset)) return false;
        A::TASK_GO_STRAIGHT_TO_COORD_RELATIVE_TO_ENTITY(c.actor, walkAnchor, offset, pace, 20000, 0);
        if (straightWalk == 0) {
            const auto now = now_ms();
            if (!c.wasMoving || !straightSinceMs) straightSinceMs = now, straightFrom = at;
            else if (std::hypot(at.x - straightFrom.x, at.y - straightFrom.y) > 2.0f) {
                straightWalk = 1;
                api->log("story_probe: straight walking works");
            } else if (now - straightSinceMs > 2500) {
                straightWalk = -1;
                api->log("story_probe: straight walking does not move the player, left out");
                return false;
            }
        }
        return true;
    };

    // --- Player 1 on the ground (g_p1Fall)
    const bool hasKnockOut = has("TASK_KNOCKED_OUT"), hasInvincible = has("SET_ENTITY_INVINCIBLE");
    const bool hasDamagedBy = has("HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY") && has("CLEAR_ENTITY_LAST_DAMAGE_ENTITY");
    const bool hasDeathSource = has("GET_PED_SOURCE_OF_DEATH");
    struct { bool down = false; Ref ped{}; std::uint64_t sinceMs = 0, helpMs = 0, safeUntilMs = 0; int percent = 0; int health = 0; } p1Down;
    const auto drop_player_one = [&](Ref ped, bool inVehicle) {
        p1Down.down = true;
        p1Down.ped = ped;
        p1Down.sinceMs = now_ms();
        p1Down.helpMs = 0;
        p1Down.percent = 0;
        if (hasInvincible) A::SET_ENTITY_INVINCIBLE(ped, true);
        if (hasSetHealth && hasHealthRead) A::SET_ENTITY_HEALTH(ped, std::max(1, A::GET_ENTITY_MAX_HEALTH(ped, false) / 4), Ref{}, false, false);
        if (hasKnockOut && !inVehicle) A::TASK_KNOCKED_OUT(ped, 600000, true);
        api->log("story_probe: player 1 is down by a teammate, waiting for a revive");
    };
    const auto raise_player_one = [&] {
        if (!p1Down.down) return;
        p1Down.down = false;
        p1Down.percent = 0;
        p1Down.safeUntilMs = now_ms() + 1500;
        if (valid(p1Down.ped) && A::DOES_ENTITY_EXIST(p1Down.ped)) {
            if (has("CLEAR_PED_TASKS_IMMEDIATELY")) A::CLEAR_PED_TASKS_IMMEDIATELY(p1Down.ped, true, true);
            if (hasSetHealth && hasHealthRead)
                A::SET_ENTITY_HEALTH(p1Down.ped, std::max(1, A::GET_ENTITY_MAX_HEALTH(p1Down.ped, false) * 6 / 10), Ref{}, false, false);
        }
        api->log("story_probe: player 1 is back on their feet");
    };

    // Stand a downed player back up beside player 1, with the same appearance (menu or automatic revive).
    const auto revive_clone = [&](CloneSlot& c, Ref curPlayer, bool inPlace) {
        if (hasResurrect) A::RESURRECT_PED(c.actor);
        else if (hasRevive) A::REVIVE_INJURED_PED(c.actor);
        if (hasSetHealth) A::SET_ENTITY_HEALTH(c.actor, 200, Ref{}, false, false);
        if (hasClearTask) A::CLEAR_PED_TASKS(c.actor, false, false);
        const Vec3 respawnPos = inPlace ? Vec3{NAN, NAN, NAN} : spot_near_player(curPlayer, hasForward, static_cast<int>(c.slotId));
        if (finite(respawnPos)) {
            A::SET_ENTITY_COORDS(c.actor, respawnPos, false, false, false, false, -1.0f);
        c.guardFreeUntilMs = now_ms() + 2000;
        }
        lock_clone_ai(c.actor, curPlayer, c.usesNpcAppearance);
        c.isDowned = false;
        c.deadSinceMs = 0;
        c.reviveHelpSinceMs = 0;
        c.revivePercent = 0;
        c.reviveGraceUntilMs = now_ms() + 1000;
        c.wasMoving = false;
        c.wasInVeh = false;
        c.wasAiming = false;
        c.underCloseAttack = false;
        c.lastAimLock = {};
        c.lastTaskHdgRad = -10.0f;
        clear_clone_veh_target(c);
        api->log("story_probe: player revived (exact appearance preserved)");
    };

    const auto clear_npc_behavior = [&](Ref ped) {
        if (hasAmbientAnims) A::SET_PED_CAN_PLAY_AMBIENT_ANIMS(ped, false);
        if (hasClearTask) A::CLEAR_PED_TASKS(ped, true, true);
        if (hasSecondaryTask) A::CLEAR_PED_SECONDARY_TASK(ped);
    };

    // The body answers to its player alone. The game's scripts still know the real Jason or Lucia, and their
    // companion's behaviour walks them off or puts them elsewhere: undone here, unless a scene or a mission insists.
    const bool canPin = has("FREEZE_ENTITY_POSITION");
    const auto unpin = [&](CloneSlot& c) {
        if (!c.pinnedUntilMs) return;
        c.pinnedUntilMs = 0;
        if (canPin) A::FREEZE_ENTITY_POSITION(c.actor, false);
    };
    // (dx, dy): the way the player pushes, 0 when they do not walk.
    const auto guard_body = [&](CloneSlot& c, Vec3 at, bool input, bool busy, float dx, float dy) {
        const auto now = now_ms();
        if (input) c.lastInputMs = now;
        if (c.pinnedUntilMs && (input || busy || now >= c.pinnedUntilMs)) unpin(c);
        if (now - c.guardSinceMs > 30000) c.guardSinceMs = now, c.guardFixes = 0;
        const bool judged = !busy && finite(at) && now >= c.guardFreeUntilMs;
        const auto say = [&](const char* what, float metres) {
            char line[180];
            std::snprintf(line, sizeof(line), "story_probe: player %zu %s (%.1f m, %d)", c.slotId + 2, what, metres, c.guardFixes);
            if (c.guardFixes < 40) api->log(line);
        };
        if (judged && c.guardFixes < 12 && finite(c.guardAt) && now - c.guardMs < 300 && dist_sq(at, c.guardAt) > 6.0f * 6.0f) {
            ++c.guardFixes;
            say("was moved by the game, put back", std::sqrt(dist_sq(at, c.guardAt)));
            A::SET_ENTITY_COORDS(c.actor, c.guardAt, false, false, false, false, -1.0f);
            clear_npc_behavior(c.actor);
            c.wasMoving = false;
            c.lastTaskHdgRad = -10.0f;
            c.guardMs = now;
            c.guardFreeUntilMs = now + 200;
            c.guardWalkAt = {NAN, NAN, NAN};
            return;
        }
        c.guardAt = at;
        c.guardMs = now;
        const float push = std::hypot(dx, dy);
        const bool sameWay = push > 0.3f && dx * c.guardDirX + dy * c.guardDirY > 0.9f * push;
        if (!sameWay) {
            c.guardDirMs = now;
            if (push > 0.3f) c.guardDirX = dx / push, c.guardDirY = dy / push;
            else c.guardDirX = c.guardDirY = 0;
        }
        // Judged only once the last order has had time to show: at rest, or pushed the same way for a while.
        const bool resting = !input && now - c.lastInputMs >= 600, walking = push > 0.3f && now - c.guardDirMs >= 1000;
        // Carried by what they stand on (a boat, a lift) is not walking.
        const bool carried = !walking && has("IS_PED_STILL") && A::IS_PED_STILL(c.actor);
        if (!judged || carried || (!resting && !walking)) {
            c.guardWalkAt = at;
            c.guardWalkMs = now;
            return;
        }
        // Going round player 1 is not the game walking them off: held for that, they could not come near.
        if (walking) {
            const Ref p1 = A::PLAYER_PED_ID();
            const Vec3 where = valid(p1) ? A::GET_ENTITY_COORDS(p1, true) : Vec3{NAN, NAN, NAN};
            if (finite(where) && dist_sq(where, at) < 3.5f * 3.5f) {
                c.guardWalkAt = at;
                c.guardWalkMs = c.guardDirMs = now;
                return;
            }
        }
        if (now - c.guardWalkMs < 250) return;
        const float mx = finite(c.guardWalkAt) ? at.x - c.guardWalkAt.x : 0, my = finite(c.guardWalkAt) ? at.y - c.guardWalkAt.y : 0;
        const float gone = std::hypot(mx, my);
        c.guardWalkAt = at;
        c.guardWalkMs = now;
        if (gone < 0.25f || (walking && mx * c.guardDirX + my * c.guardDirY > 0.1f * gone)) return;
        ++c.guardFixes;
        say(walking ? "walked another way than their player's, turned back" : "walked without their player, stopped", gone);
        lock_clone_ai(c.actor, A::PLAYER_PED_ID(), c.usesNpcAppearance);
        clear_npc_behavior(c.actor);
        c.wasMoving = false;
        c.lastTaskHdgRad = -10.0f;
        c.guardDirMs = now;
        if (walking) return;
        if (hasStand) A::TASK_STAND_STILL(c.actor, -1);
        // A script that insists: held on the spot until the player pushes the stick.
        if (canPin && c.guardFixes >= 2) {
            A::FREEZE_ENTITY_POSITION(c.actor, true);
            c.pinnedUntilMs = now + 5000;
        }
    };

    std::vector<Ref> retiredActors;
    // 4PlayersCoop v1.1.0 (vyksav), adapted for TwinPort on 2026-12-18.
    struct Removal {
        CloneSlot clone;
        bool recreate;
        bool reported = false;
        bool handbackRequested = false;
        std::uint64_t deadline;
        std::uint64_t nextAttempt = 0;
    };
    std::vector<Removal> removals;
    const auto slot_cleaning = [&](std::size_t slot) {
        return std::any_of(removals.begin(), removals.end(), [slot](const Removal& removal) {
            return removal.clone.slotId == slot;
        });
    };
    const auto can_release_actor = [&](const CloneSlot& clone) {
        if (!hasRemovalContext || !SHVI_API_HAS(api, native_call_succeeded) ||
            !api->native_call_succeeded || !hasMissionCheck || !hasMissionOwner) return false;
        if (clone.borrowed) return true;
        if (clone.usesNpcAppearance) return hasNoLongerNeed;
        if (valid(clone.persChar)) return hasDespawnPers;
        return hasDeletePed;
    };
    const auto release_actor = [&](const CloneSlot& clone, bool recreate) {
        if (clone.pinnedUntilMs && canPin) A::FREEZE_ENTITY_POSITION(clone.actor, false);
        removals.push_back({clone, recreate, false, false, now_ms() + 12000});
    };
    const bool hasSpeechBond = has("_PED_APPLY_SPEECH_RELATIONSHIP") && has("_PED_REMOVE_SPEECH_RELATIONSHIP");
    const bool hasTalkLook = has("SET_PED_CAN_USE_AUTO_CONVERSATION_LOOKAT");
    const bool hasFreeze = has("FREEZE_ENTITY_POSITION");
    const auto give_back = [&](Ref ped, Vec3 home, bool visible, std::uint32_t group, std::uint32_t groupDefault) {
        if (hasClearTask) A::CLEAR_PED_TASKS(ped, false, false);
        if (hasKeepTask) A::SET_PED_KEEP_TASK(ped, false);
        if (hasBlockAI) A::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(ped, false);
        if (hasAmbientAnims) A::SET_PED_CAN_PLAY_AMBIENT_ANIMS(ped, true);
        if (hasNoFriendlyDmg && hasGetRelGroup) {
            if (const auto now = A::GET_PED_RELATIONSHIP_GROUP_HASH(ped)) A::SET_ENTITY_CAN_BE_DAMAGED_BY_RELATIONSHIP_GROUP(ped, true, now);
        }
        if (hasSetRelGroup && group) A::SET_PED_RELATIONSHIP_GROUP_HASH(ped, group);
        if (hasSetRelDef && groupDefault) A::SET_PED_RELATIONSHIP_GROUP_DEFAULT_HASH(ped, groupDefault);
        if (finite(home)) A::SET_ENTITY_COORDS(ped, home, false, false, false, false, -1.0f);
        if (hasFreeze && home.z > 1000.0f) A::FREEZE_ENTITY_POSITION(ped, true);  // parked in the sky, as it was
        if (hasSetVisible) A::SET_ENTITY_VISIBLE(ped, visible);
    };
    const auto poll_removal = [&](Removal& removal, Ref player, std::uint64_t now) {
        const auto& clone = removal.clone;
        const Ref actor = clone.actor;
        const bool exists = A::DOES_ENTITY_EXIST(actor);
        if (!dispatched()) return false;
        if (!exists) return true;
        if (clone.borrowed) {
            // Player 1 may have switched to them meanwhile: then they are where they should be.
            if (!clone.borrowedTaken && !same(actor, A::PLAYER_PED_ID()))
                give_back(actor, clone.borrowedHome, clone.borrowedVisible, clone.npcRelationship, clone.npcDefaultRelationship);
            return true;
        }
        const bool mission = A::IS_ENTITY_A_MISSION_ENTITY(actor);
        if (!dispatched()) return false;
        if (removal.handbackRequested && !mission) return true;
        const Ref livePlayer = A::PLAYER_PED_ID();
        if (!dispatched() || !valid(livePlayer) || same(actor, player) || same(actor, livePlayer) ||
            now >= removal.deadline || now < removal.nextAttempt) return false;
        if (!shvi::invoke<std::int32_t>(removalContext) || !dispatched()) return false;
        if (mission) {
            const bool owner = A::DOES_ENTITY_BELONG_TO_THIS_SCRIPT(actor);
            if (!dispatched() || !owner) return false;
        }
        removal.nextAttempt = now + 500;
        if (valid(clone.persChar)) {
            const Ref current = A::_GET_PERSCHAR_PED_INDEX(clone.persChar);
            if (!dispatched() || !same(current, actor)) return false;
            A::_FORCE_DESPAWN_PERSCHAR(clone.persChar);
        } else if (clone.usesNpcAppearance) {
            if (hasGetRelGroup && hasNoFriendlyDmg) {
                const auto group = A::GET_PED_RELATIONSHIP_GROUP_HASH(livePlayer);
                if (!dispatched()) return false;
                if (group != 0) {
                    A::SET_ENTITY_CAN_BE_DAMAGED_BY_RELATIONSHIP_GROUP(actor, true, group);
                    if (!dispatched()) return false;
                }
            }
            if (hasSetRelGroup) {
                A::SET_PED_RELATIONSHIP_GROUP_HASH(actor, clone.npcRelationship);
                if (!dispatched()) return false;
            }
            if (hasSetRelDef && clone.npcDefaultRelationship != 0) {
                A::SET_PED_RELATIONSHIP_GROUP_DEFAULT_HASH(actor, clone.npcDefaultRelationship);
                if (!dispatched()) return false;
            }
            if (hasKeepTask) {
                A::SET_PED_KEEP_TASK(actor, false);
                if (!dispatched()) return false;
            }
            if (hasClearTask) {
                A::CLEAR_PED_TASKS(actor, false, false);
                if (!dispatched()) return false;
            }
            if (hasBlockAI) {
                A::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(actor, clone.npcBlockedEvents);
                if (!dispatched()) return false;
            }
            if (hasAmbientAnims) {
                A::SET_PED_CAN_PLAY_AMBIENT_ANIMS(actor, true);
                if (!dispatched()) return false;
            }
            Ref copy = actor;
            A::SET_ENTITY_AS_NO_LONGER_NEEDED(shvi_p2u(&copy));
            removal.handbackRequested = dispatched();
        } else {
            Ref copy = actor;
            A::DELETE_PED(shvi_p2u(&copy));
        }
        return false; // Confirm against the original identity on a later tick.
    };

    Ref player{};
    while (!valid(player = A::PLAYER_PED_ID()) || !A::IS_PLAYER_PLAYING(A::GET_PLAYER_INDEX()) ||
           (hasGameplayView && !A::IS_GAMEPLAY_CAM_RENDERING()) ||
           (hasScreenFade && !A::IS_SCREEN_FADED_IN())) {
        api->script_wait(250);
    }
    api->log("story_probe: gameplay visible, waiting for deliberate clone creation");
    char externalMods[2]{};
    const bool externalModsEnabled = GetEnvironmentVariableA("LARP_COOP_EXTERNAL_MODS", externalMods, 2) == 1 &&
                                     externalMods[0] == '1';
    if (externalModsEnabled) {
        using WorldReady = void (*)();
        const auto notify = reinterpret_cast<WorldReady>(
            GetProcAddress(GetModuleHandleA(nullptr), "vodka_coop_world_ready"));
        if (notify) notify();
    }

    XInputLoader xinput;
    xinput.init();
    if (xinput.getState) {
        XInputState probeSt[4]{};
        char xmsg[128];
        std::snprintf(xmsg, sizeof(xmsg), "story_probe: XInput ready (slots: 0=%d 1=%d 2=%d 3=%d)",
                      xinput.poll(0, probeSt[0]) ? 1 : 0, xinput.poll(1, probeSt[1]) ? 1 : 0,
                      xinput.poll(2, probeSt[2]) ? 1 : 0, xinput.poll(3, probeSt[3]) ? 1 : 0);
        api->log(xmsg);
    } else {
        api->log("story_probe: XInput unavailable");
    }

    WinMmLoader winmm;
    winmm.init();
    WinMmPadInfo winmmPads[kMaxWinMmPads]{};
    int winmmCount = winmm.scan(winmmPads);
    {
        char wmsg[160];
        std::snprintf(wmsg, sizeof(wmsg), "story_probe: WinMM pads detected=%d (0=%s 1=%s 2=%s 3=%s)",
                      winmmCount,
                      winmmPads[0].connected ? device_name(InputDevice::Joy0, winmmPads) : "none",
                      winmmPads[1].connected ? device_name(InputDevice::Joy1, winmmPads) : "none",
                      winmmPads[2].connected ? device_name(InputDevice::Joy2, winmmPads) : "none",
                      winmmPads[3].connected ? device_name(InputDevice::Joy3, winmmPads) : "none");
        api->log(wmsg);
    }
    std::uint64_t lastWinMmScanMs = now_ms();

    struct PendingSpawn {
        std::unique_ptr<trainer::Trainer> sample;
        std::uint64_t startMs = 0;
        std::uint64_t waitingSinceMs = 0;
        std::size_t slotId = 0;
        bool reportedDelayed = false;
        Ref recipient{};
        std::uint64_t model = 0;
    };

    std::vector<PendingSpawn> pendingSpawns;
    std::array<ClonePreferences, kMaxClones> slotPreferences{};
    std::array<bool, kMaxClones> spawnFailed{};
    coop_input::Bridge inputBridge;
    coop_input::Snapshot hostInput;
    char inputTraceFlag[2]{};
    const bool inputCadenceEnabled =
        GetEnvironmentVariableA("TWINPORT_INPUT_CADENCE_TRACE", inputTraceFlag, sizeof(inputTraceFlag)) == 1 &&
        inputTraceFlag[0] == '1';
    InputCadenceTrace inputCadence;
    const char* driverRumbleMode = std::getenv("TWINPORT_DRIVER_RUMBLE");
    const bool driverRumbleEnabled = !driverRumbleMode || std::strcmp(driverRumbleMode, "0") != 0;
    int remoteSlot = -1;  // TwinPort Labs Remote: controller slot lent to the network pad
    static_assert(sizeof(coop_input::RemoteGamepad) == sizeof(XInputGamepad));
    std::uint32_t lastHostMask = UINT32_MAX;
    InputDevice protagonistDevice = InputDevice::None; // Automatic
    bool inputPreferencesLoaded = false;
    // What coop-input.cfg said when last read or written: only a change of the file itself is the launcher's.
    // A Start drop-in changes slotPreferences in memory and must survive the next re-read.
    InputDevice fileProtagonist = InputDevice::None;
    std::array<ClonePreferences, kMaxClones> filePreferences{};
    std::uint64_t lastPreferenceCheckMs = 0, lastLiveStateMs = 0;
    std::string lastLiveState;
    const MoveMode mode = hasWalkTask ? MoveMode::Anim : MoveMode::Direct;
    const auto find_pending_clone = [&](std::size_t slotId) {
        return std::find_if(pendingSpawns.begin(), pendingSpawns.end(), [slotId](const PendingSpawn& spawn) {
            return spawn.slotId == slotId;
        });
    };
    const auto request_create = [&](std::size_t slotId, std::uint64_t model = 0) {
        if (slotId >= kMaxClones || find_active_clone(clones, slotId) != clones.end() ||
            find_pending_clone(slotId) != pendingSpawns.end() || slot_cleaning(slotId)) return false;
        // The image bench measures one player alone: nobody joins until it ends.
        if (secondView.bench_active()) {
            set_status("Image bench running: players can join once it ends");
            api->log("story_probe: TwinPort bench running, a player join was refused");
            return false;
        }
        PendingSpawn spawn{};
        spawn.slotId = slotId;
        spawn.model = model;
        pendingSpawns.push_back(std::move(spawn));
        spawnFailed[slotId] = false;
        return true;
    };

    std::uint64_t lastAiLockMs = 0;
    std::uint64_t lastTickMs = now_ms();
    bool dynamicCameraSelected = false;
    std::array<coop_health::Gauge, 4> gauges{};  // P1..P4
    std::array<Ref, 4> gaugeActors{};
    std::uint64_t lastGaugeMs = 0;
    std::uint64_t lastHudCalibMs = 0;
    TeamBlip teamBlips[3];
    std::uint64_t nextBlipUpdateMs = 0;
    bool dropInCamera = false;              // turn the dynamic camera on once a dropped-in clone exists
    // Start opens the choice of a character; the player joins with it.
    struct JoinPick {
        std::size_t pad;
        std::size_t player;  // 2 to 4
        std::uint64_t untilMs;
        int choice = 0;
        std::uint16_t buttons = 0xFFFF;  // held when it opened: not a press
        bool stickArmed = false;
    };
    static constexpr std::uint64_t kJoinPickMs = 30000;
    // Jason and Lucia play together: the other protagonist first, then a copy of player 1.
    static const auto join_models = [](Ref player) {
        const auto one = trainer::ModelOf(player);
        return one == kModelLucia ? std::array<std::uint64_t, 2>{kModelJason, kModelLucia}
                                  : std::array<std::uint64_t, 2>{kModelLucia, kModelJason};
    };
    std::optional<JoinPick> joinPick;
    std::array<std::uint64_t, 4> leaveSinceMs{};
    std::array<bool, 4> leaveArmed{};
    std::array<bool, kMaxClones> joinedAs{};  // this slot's pending player chose who to be
    bool prevStart[4]{true, true, true, true};  // Start held while loading must not add a player
    bool coopCamPausedForVeh = false;
    std::uint64_t nextCameraAttemptMs = 0;
    std::uint64_t p1AimHoldUntilMs = 0;

    bool prevJump[static_cast<int>(InputDevice::Count)]{};
    bool prevVehToggle[static_cast<int>(InputDevice::Count)]{};
    bool prevWeaponCycle[static_cast<int>(InputDevice::Count)]{};
    bool prevInteract[static_cast<int>(InputDevice::Count)]{};
    bool menuWasBlocking = false;
    bool menuReleaseGuard = false;
    PassengerEntry passengerEntry;
    bool primaryEnterWasDown = false;
    const bool legacyDemo = g_demoEnabled && !menuAvailable;
    struct AppearanceRequest {
        std::size_t slot;
        Ref recipient;
        bool aimed;
        int candidateIndex = 0;
        Ref highlightedNpc{};
        bool immediate = false;
    };
    bool borrowingEnabled = true;
    bool clonePickupsEnabled = true;
    bool sharePickupsEnabled = false;  // each player their own bag, unless the menu says otherwise
    bool autoProtUsesKeyboard = false;
    Vec3 lastKnownPlayerPos{};
    bool hasLastPlayerPos = false;
    bool pendingRespawnReunite = false;
    GamepadMenuPoller padMenu;
    ProtagonistCombatState protCombat{};
    std::uint64_t pendingTeamWeaponSyncAtMs = 0;
    std::uint64_t lastIdleCamPokeMs = 0;
    bool idleCamPokeBack = false;
    std::optional<AppearanceRequest> appearanceRequest;
    // A story character P2 asked for, kept beside P2 until it stays visible: early in the story the game
    // hides Lucia every tick, so P2 keeps their character instead of becoming invisible.
    struct StorySwap {
        std::size_t slot;
        Ref oldActor;
        Ref pc;
        Ref ped;
        bool spawnedByUs;
        Vec3 home;
        std::string name;
        std::uint32_t hash;
        std::uint64_t startMs;
        int visibleTicks = 0;
        bool borrowed = false;
        bool wasVisible = true;
        bool persona = false;  // Jason or Lucia called by the game's own character service
    };
    Trial tryRespawn{"respawn-partner"}, tryHands{"hold-hands"}, tryRoads{"road-map"};
    bool personaNext = false, personaCalled = false;
    int personaTries = 0;
    // A player who has just become a copy of the other protagonist: take the real one instead, if the story lets us.
    std::optional<std::size_t> wantReal;
    std::string realAnswer;               // the last answer, logged when it changes
    int realRefusals = 0;
    std::uint64_t realAgainAtMs = 0;
    std::size_t realAgainSlot = 0;
    std::uint64_t nextPartnerLookMs = 0;
    // The story shows a scene of its own (a cutscene, a change of protagonist, a black screen): one whole
    // picture, and nobody but the game moves the actors.
    bool storyScene = false;
    std::uint64_t sceneSinceMs = 0, sceneCountMs = 0;
    int sceneChanges = 0;
    bool sceneByCamera = true;
    // Taken one after the other, the next only once the game has gone on after the last.
    Trial tryPartner{"real-protagonist"}, tryTalk{"partner-talk"}, tryRise{"player-one-rise"};
    std::uint64_t togetherSinceMs = 0;
    // Player 1 and the real second protagonist play together: the game's own "partners in free roam" speech
    // relationship is on for both, as its script does, so they talk to each other.
    Ref partnerA{}, partnerB{};
    std::uint64_t interactUntilMs = 0, interactAnswerMs = 0;
    bool interactNegative = false;
    std::uint16_t partnerButtons = 0xFFFF;
    std::optional<StorySwap> storySwap;
    std::string appearanceMessage;
    KeyEdge appearanceConfirm{shvi::ui::vk::Return};
    KeyEdge appearanceCancel{shvi::ui::vk::Back};
    KeyEdge appearancePrev{shvi::ui::vk::Left};
    KeyEdge appearanceNext{shvi::ui::vk::Right};
    std::array<KeyEdge, 4> menuKeys{{
        {shvi::ui::vk::Up}, {shvi::ui::vk::Down}, {shvi::ui::vk::Return}, {shvi::ui::vk::Back}
    }};
    std::vector<ProtectedDriver> protectedDrivers;
    // 4PlayersCoop v2.0.0 (vyksav), adapted for TwinPort on 2026-12-18.
    Ref exclusiveVehicle{};
    Ref exclusiveDriver{};
    std::uint64_t exclusiveUntilMs = 0;
    const auto release_exclusive_driver = [&] {
        if (!valid(exclusiveVehicle)) return true;
        const bool exists = A::DOES_ENTITY_EXIST(exclusiveVehicle);
        if (!dispatched()) return false;
        if (exists) {
            A::SET_VEHICLE_EXCLUSIVE_DRIVER(exclusiveVehicle, Ref{}, 0);
            if (!dispatched()) return false;
        }
        exclusiveVehicle = {};
        exclusiveDriver = {};
        exclusiveUntilMs = 0;
        api->log("story_probe: passenger exclusive driver released");
        return true;
    };
    const auto restore_vehicle_lock = [&](const ProtectedDriver& guard) {
        if (!A::DOES_ENTITY_EXIST(guard.vehicle)) return;
        if (canLockDoors && guard.doorLockStatus < 2 && A::GET_VEHICLE_DOOR_LOCK_STATUS(guard.vehicle) == 2) {
            A::SET_VEHICLE_DOORS_LOCKED(guard.vehicle, guard.doorLockStatus);
        }
        if (canLockForPlayer && !guard.playerLock) {
            A::SET_VEHICLE_DOORS_LOCKED_FOR_ALL_PLAYERS(guard.vehicle, false);
        }
    };
    const auto release_protected_drivers = [&] {
        for (const auto& guard : protectedDrivers) restore_vehicle_lock(guard);
        protectedDrivers.clear();
        release_exclusive_driver();
    };

    auto is_already_tracked = [&](Ref ped) {
        for (const auto& c : clones) {
            if (same(c.actor, ped)) return true;
        }
        return std::any_of(removals.begin(), removals.end(), [ped](const Removal& removal) {
            return same(removal.clone.actor, ped);
        });
    };

    update_hud_ready(clones, false, winmmPads);

    if (coopCam.supported) api->log(g_keyboardRegistered ? "story_probe: Ctrl+6 ready (window keyboard events)"
                                                        : "story_probe: Ctrl+6 ready (keyboard polling)");

    while (true) {
        api->script_wait((!pendingSpawns.empty() || !removals.empty() || !clones.empty() || coopCam.active || menu.IsOpen() ||
                          secondView.bench.asked) ? 0 : 30);

        std::uint64_t tNow = now_ms();
        float dt = static_cast<float>(tNow - lastTickMs) / 1000.0f;
        if (dt > 0.1f) dt = 0.1f;
        if (dt < 0.004f) dt = 0.004f;
        lastTickMs = tNow;

        player = A::PLAYER_PED_ID();
        if (!valid(player) || !A::IS_PLAYER_PLAYING(A::GET_PLAYER_INDEX())) {
            if (inputCadenceEnabled) inputCadence = {};
            if (weaponWheelEnabled) {
                for (auto& clone : clones) clone.weaponWheel = {};
            }
            if (audioSourceEnabled) audioSource.stop();
            passengerEntry.redirect(false);
            passengerEntry.take_request();
            menu.SetOpen(false);
            g_menuOpen.store(false);
            appearanceRequest.reset();
            if (driverRumbleEnabled) inputBridge.SetDriverRumble(-1);
            inputBridge.SetRoute(coop_input::Route::Legacy);
            if (g_demoTarget) set_demo_target(0);
            release_protected_drivers();
            primaryEnterWasDown = false;
            if (coopCam.active) coopCam.disable();
            secondView.stop();
            coopCamPausedForVeh = false;
            nextCameraAttemptMs = 0;
            continue;
        }
        if (audioSourceEnabled) audioSource.tick(player);

        if (!g_keyboardRegistered) poll_hotkeys();

        XInputState padStates[4]{};
        bool padConnected[4]{false, false, false, false};
        coop_input::ReadStamp inputStamp;
        const bool traceLocalInput = inputCadenceEnabled && !clones.empty();
        const bool hostRouting = inputBridge.Read(hostInput, traceLocalInput || driverRumbleEnabled ? &inputStamp : nullptr);
        if (hostRouting) {
            if (hostInput.connected != lastHostMask) {
                lastHostMask = hostInput.connected;
                char status[96];
                std::snprintf(status, sizeof(status),
                              "story_probe: controller presence 1=%d 2=%d 3=%d 4=%d",
                              bool(lastHostMask & 1), bool(lastHostMask & 2),
                              bool(lastHostMask & 4), bool(lastHostMask & 8));
                api->log(status);
            }
            if (!inputPreferencesLoaded) {
                read_input_preferences(protagonistDevice, slotPreferences);
                fileProtagonist = protagonistDevice;
                filePreferences = slotPreferences;
                inputPreferencesLoaded = true;
                api->log("story_probe: shared LARP input ready");
            } else if (tNow - lastPreferenceCheckMs >= 1000) {
                // The launcher may change the assignment while the game runs.
                lastPreferenceCheckMs = tNow;
                InputDevice main = InputDevice::None;
                std::array<ClonePreferences, kMaxClones> fresh{};
                if (read_input_preferences(main, fresh) && (main != fileProtagonist || !std::equal(
                        fresh.begin(), fresh.end(), filePreferences.begin(), [](const auto& a, const auto& b) {
                            return a.device == b.device && a.autoAssignDevice == b.autoAssignDevice;
                        }))) {
                    fileProtagonist = main;
                    filePreferences = fresh;
                    protagonistDevice = main;
                    slotPreferences = fresh;
                    for (auto& clone : clones) {
                        clone.device = InputDevice::None;  // reassigned below from the new preferences
                        clone.lastTaskHdgRad = -10.0f;
                    }
                    std::fill(std::begin(prevJump), std::end(prevJump), true);
                    std::fill(std::begin(prevVehToggle), std::end(prevVehToggle), true);
                    std::fill(std::begin(prevWeaponCycle), std::end(prevWeaponCycle), true);
                    if (g_demoTarget) set_demo_target(0);
                    api->log("story_probe: controller assignment changed by the launcher");
                }
            }
            for (std::size_t slot = 0; slot < kControllerSlots.size(); ++slot) {
                padConnected[slot] = (hostInput.connected & (1u << slot)) != 0;
                padStates[slot].Gamepad = host_gamepad(hostInput.pads[slot]);
            }
            for (auto& pad : winmmPads) pad = {};
        } else {
            for (std::uint32_t s = 0; s < 4; ++s) padConnected[s] = xinput.poll(s, padStates[s]);
            if (tNow - lastWinMmScanMs >= 2000) {
                lastWinMmScanMs = tNow;
                winmm.scan(winmmPads);
            } else {
                winmm.poll_all(winmmPads);
            }
        }
        // TwinPort Labs Remote: the network pad takes the highest free controller slot. It joins with
        // Start like a local pad, and the game's own input (the first player) never sees it.
        if (secondView.hidePad >= 1 && secondView.hidePad <= 4) padConnected[secondView.hidePad - 1] = false;
        if (coop_input::RemoteGamepad remote{}; coop_input::ReadRemotePad(remote)) {
            if (remoteSlot < 0 || padConnected[remoteSlot]) {
                remoteSlot = choose_remote_controller_slot(padConnected, protagonistDevice);
                char line[96];
                if (remoteSlot >= 0) {
                    std::snprintf(line, sizeof(line), "story_probe: TwinPort remote pad on controller %d", remoteSlot + 1);
                } else {
                    std::snprintf(line, sizeof(line), "story_probe: no free controller slot for TwinPort remote pad");
                }
                api->log(line);
            }
            if (remoteSlot >= 0) {
                padConnected[remoteSlot] = true;
                std::memcpy(&padStates[remoteSlot].Gamepad, &remote, sizeof(remote));
            }
        } else if (remoteSlot >= 0) {
            api->log("story_probe: TwinPort remote pad silent, controller slot released");
            remoteSlot = -1;
        }
        if (inputCadenceEnabled) {
            if (traceLocalInput && hostRouting && remoteSlot < 0) {
                inputCadence.sample(api, inputStamp);
            } else {
                inputCadence = {};
            }
        }
        const auto reserved_for_clone = [&](InputDevice device) {
            return std::any_of(slotPreferences.begin(), slotPreferences.end(), [&](const auto& slot) {
                return !slot.autoAssignDevice && slot.device == device;
            });
        };
        const auto resolve_protagonist = [&] {
            if (hostRouting) {
                if (protagonistDevice != InputDevice::None) return protagonistDevice;
                for (std::size_t slot = 0; slot < kControllerSlots.size(); ++slot) {
                    const auto device = kControllerSlots[slot];
                    if (static_cast<int>(slot) != remoteSlot && !reserved_for_clone(device) &&
                        is_device_available(device, padConnected, winmmPads)) return device;
                }
                return reserved_for_clone(InputDevice::Keyboard) ? InputDevice::None : InputDevice::Keyboard;
            }
            for (const auto device : {InputDevice::Pad0, InputDevice::Joy0, InputDevice::Pad1,
                                      InputDevice::Pad2, InputDevice::Pad3}) {
                if (is_remote_controller(device, remoteSlot)) continue;
                if (is_device_available(device, padConnected, winmmPads)) return device;
            }
            return InputDevice::None;
        };
        auto primaryPad = resolve_protagonist();
        const auto has_main_device = [&] {
            return primaryPad != InputDevice::None && (primaryPad != InputDevice::Keyboard || hostRouting) &&
                is_device_available(primaryPad, padConnected, winmmPads);
        };
        if (!legacyDemo) {
            bool changed = false;
            for (auto& clone : clones) {
                if (clone.device == primaryPad || !is_device_available(clone.device, padConnected, winmmPads)) {
                    changed |= clone.device != InputDevice::None;
                    clone.device = InputDevice::None;
                }
            }
            for (auto& clone : clones) {
                const auto previous = clone.device;
                const auto& preference = slotPreferences[clone.slotId];
                if (preference.autoAssignDevice &&
                    (previous == InputDevice::None || previous == InputDevice::Keyboard)) {
                    clone.device = pick_default_device(clones, padConnected, winmmPads, primaryPad, slotPreferences, previous);
                } else if (previous == InputDevice::None && !preference.autoAssignDevice &&
                           preference.device != primaryPad && is_device_available(preference.device, padConnected, winmmPads) &&
                           !device_in_use(clones, preference.device)) {
                    clone.device = preference.device;
                }
                changed |= clone.device != previous;
            }
            if (changed) update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
        }
        // Drop-in: Start on a controller that is not playing yet adds that player (up to 4).
        // Only the protagonist's controller reaches the game, so this Start never pauses it.
        const auto free_join_slot = [&](InputDevice device) {
            std::array<bool, kMaxClones> busy{};
            for (std::size_t slot = 0; slot < kMaxClones; ++slot) {
                busy[slot] = find_active_clone(clones, slot) != clones.end() ||
                    find_pending_clone(slot) != pendingSpawns.end() || slot_cleaning(slot);
            }
            return drop_in_slot(slotPreferences, busy, device);
        };
        const auto join = [&](std::size_t pad, std::uint64_t model) {
            const auto device = kControllerSlots[pad];
            const auto slot = free_join_slot(device);
            if (slot >= kMaxClones || !request_create(slot, model)) return;
            slotPreferences[slot] = {device, false};
            joinedAs[slot] = model != 0;
            dropInCamera = true;
            char line[112];
            std::snprintf(line, sizeof(line), "story_probe: controller %zu joins as player %zu, character %s",
                          pad + 1, slot + 2, model ? protagonist_model_name(model) : "as player 1");
            api->log(line);
            set_status("A player joined");
        };
        for (std::size_t pad = 0; pad < kControllerSlots.size(); ++pad) {
            const bool start = padConnected[pad] && (padStates[pad].Gamepad.wButtons & kXInputStart) != 0;
            const bool startEdge = start && !prevStart[pad];
            if (startEdge && static_cast<int>(pad) == remoteSlot) {
                api->log("story_probe: TwinPort remote START edge received");
            }
            const auto device = kControllerSlots[pad];
            const bool deviceAlreadyPlaying = startEdge && device_in_use(clones, device);
            const bool canJoin = !joinPick && !legacyDemo && device != primaryPad && !deviceAlreadyPlaying;
            if (startEdge && static_cast<int>(pad) == remoteSlot && !canJoin) {
                api->log(joinPick ? "story_probe: TwinPort remote START ignored; another player is choosing"
                                  : legacyDemo ? "story_probe: TwinPort remote START ignored during controller test"
                                  : device == primaryPad ? "story_probe: TwinPort remote START is assigned to player 1"
                                  : "story_probe: TwinPort remote START controller is already playing");
            }
            if (startEdge && canJoin) {
                const auto slot = free_join_slot(device);
                // The Remote client sees nothing of this window before it has joined: no choice there.
                if (!menuAvailable || static_cast<int>(pad) == remoteSlot || secondView.bench_active()) {
                    if (static_cast<int>(pad) == remoteSlot && slot >= kMaxClones) {
                        api->log("story_probe: TwinPort remote START ignored; no free player slot");
                    } else {
                        join(pad, join_models(player)[0]);
                    }
                }
                else if (slot < kMaxClones) joinPick = JoinPick{pad, slot + 2, tNow + kJoinPickMs};
            }
            prevStart[pad] = start;
        }
        if (joinPick) {
            auto& pick = *joinPick;
            const auto device = kControllerSlots[pick.pad];
            if (!padConnected[pick.pad] || tNow >= pick.untilMs || device == primaryPad || device_in_use(clones, device) ||
                (menuAvailable && menu.IsOpen())) {
                joinPick.reset();
            } else {
                const auto& gp = padStates[pick.pad].Gamepad;
                const auto pressed = static_cast<std::uint16_t>(gp.wButtons & ~pick.buttons);
                pick.buttons = gp.wButtons;
                const float x = normalize_stick(gp.sThumbLX, kXInputLeftDeadzone);
                int step = ((pressed & kXInputDpadRight) ? 1 : 0) - ((pressed & kXInputDpadLeft) ? 1 : 0);
                if (std::fabs(x) < 0.3f) pick.stickArmed = true;
                else if (pick.stickArmed && std::fabs(x) > 0.6f) pick.stickArmed = false, step = x > 0.0f ? 1 : -1;
                constexpr int count = 2;
                if (step) {
                    pick.choice = (pick.choice + step + count) % count;
                    pick.untilMs = tNow + kJoinPickMs;
                }
                if (pressed & kXInputA) {
                    const auto chosen = pick;
                    joinPick.reset();
                    join(chosen.pad, join_models(player)[static_cast<std::size_t>(chosen.choice)]);
                } else if (pressed & kXInputB) {
                    joinPick.reset();
                }
            }
        }
        if (hostRouting && tNow - lastLiveStateMs >= 1000 && !coop_input::LiveStatePath().empty()) {
            lastLiveStateMs = tNow;
            std::array<InputDevice, kMaxClones + 1> players{};
            players[0] = has_main_device() ? primaryPad : InputDevice::None;
            for (std::size_t slot = 0; slot < kMaxClones; ++slot) {
                const auto clone = find_active_clone(clones, slot);
                players[slot + 1] = clone != clones.end() ? clone->device : InputDevice::None;
            }
            const auto state = live_input_state(players);
            if (state != lastLiveState && coop_input::SavePreferences(coop_input::LiveStatePath(), state)) {
                lastLiveState = state;
                char line[120];
                std::snprintf(line, sizeof(line), "story_probe: in-game assignment player1=%d player2=%d player3=%d player4=%d",
                              input_preference_value(players[0], false), input_preference_value(players[1], false),
                              input_preference_value(players[2], false), input_preference_value(players[3], false));
                api->log(line);
            }
        }

        bool pruned = false;
        for (auto it = clones.begin(); it != clones.end();) {
            if (is_owned_clone(it->actor, player)) {
                ++it;
                continue;
            }
            // Player 1 has become the protagonist player 2 was playing: player 2 takes the other one.
            const bool switched = it->borrowed && valid(it->actor) && same(it->actor, A::PLAYER_PED_ID());
            const auto slot = it->slotId;
            const auto other = it->independentModel == kModelJason ? kModelLucia : kModelJason;
            it = clones.erase(it);
            pruned = true;
            if (switched && request_create(slot, other)) {
                joinedAs[slot] = true;
                api->log("story_probe: protagonist changed, player 2 takes the other one");
            }
        }
        if (g_demoTarget && (!has_main_device() ||
            find_active_clone(clones, g_demoTarget - 1) == clones.end())) {
            set_demo_target(0);
            update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
        } else if (pruned) {
            update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
        }

        for (auto it = removals.begin(); it != removals.end();) {
            if (!poll_removal(*it, player, tNow)) {
                if (tNow >= it->deadline && !it->reported) {
                    it->reported = true;
                    api->log("story_probe: removal unconfirmed, slot reserved");
                    set_status("Player removal remains unconfirmed");
                }
                ++it;
                continue;
            }
            if (it->clone.usesNpcAppearance) retiredActors.push_back(it->clone.actor);
            const auto slot = it->clone.slotId;
            const bool recreate = it->recreate;
            const std::uint64_t copyOf = it->clone.borrowed ? it->clone.independentModel : 0;
            it = removals.erase(it);
            api->log("story_probe: player removal confirmed");
            if (recreate) request_create(slot, copyOf);
        }

        const auto request_remove = [&](std::size_t slotId, bool recreate = false) {
            const auto selected = find_active_clone(clones, slotId);
            if (selected == clones.end() || slot_cleaning(slotId) ||
                find_pending_clone(slotId) != pendingSpawns.end()) return false;
            if (!can_release_actor(*selected)) {
                set_status("Removal unavailable in this build");
                char line[160];
                std::snprintf(line, sizeof(line), "story_probe: removal unavailable (context=%d result=%d mission=%d owner=%d delete=%d)",
                              hasRemovalContext, SHVI_API_HAS(api, native_call_succeeded) && api->native_call_succeeded,
                              hasMissionCheck, hasMissionOwner, hasDeletePed);
                api->log(line);
                return false;
            }
            release_actor(*selected, recreate);
            clones.erase(selected);
            if (g_demoTarget == slotId + 1) set_demo_target(0);
            update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
            set_status("Removing player...");
            api->log("story_probe: player removal requested");
            return true;
        };

        // START held for 3 s: that player leaves. The press that joined does not count until it is let go.
        // Scripts stand still while the game is paused: a START held across that is the one that ended the pause.
        if (tNow - lastStartLookMs > 300) leaveArmed.fill(false), leaveSinceMs.fill(0);
        lastStartLookMs = tNow;
        for (std::size_t pad = 0; pad < kControllerSlots.size(); ++pad) {
            const auto owner = std::find_if(clones.begin(), clones.end(),
                [&](const CloneSlot& c) { return c.device == kControllerSlots[pad]; });
            if (owner == clones.end()) {
                leaveArmed[pad] = false;
                leaveSinceMs[pad] = 0;
                continue;
            }
            const bool down = padConnected[pad] && (padStates[pad].Gamepad.wButtons & kXInputStart) != 0;
            // Tapped: the game pauses, and that pad works its menu too.
            if (!down && padConnected[pad] && leaveSinceMs[pad] && tNow - leaveSinceMs[pad] < 400 && !menu.IsOpen() && secondView.pauseBy) {
                secondView.pauseBy(static_cast<unsigned>(pad));
                api->log("story_probe: START tapped by another player, the game pauses");
            }
            if (!down) leaveArmed[pad] = true;
            if (!down || !leaveArmed[pad]) leaveSinceMs[pad] = 0;
            else if (!leaveSinceMs[pad]) leaveSinceMs[pad] = tNow;
            const auto held = leaveSinceMs[pad] ? tNow - leaveSinceMs[pad] : 0;
            owner->leavePercent = held >= 400 ? static_cast<int>(std::min<std::uint64_t>(100, held / 30)) : 0;
            if (held < 3000) continue;
            const auto slot = owner->slotId;
            leaveArmed[pad] = false;
            leaveSinceMs[pad] = 0;
            owner->leavePercent = 0;
            bags[slot].dirty = true;
            save_bag(slot);
            api->log("story_probe: START held, the player leaves");
            request_remove(slot);
            break;  // the list has changed
        }

        const GamepadMenuEvents padMenuEv = padMenu.poll(
            padStates, padConnected, winmmPads, tNow, menu.IsOnTestingPage());
        refresh_language(api);
        if (logCurrentLanguage) {
            // Logged only: its numbering in this game is not verified, so the menu follows LARP_GAME_LANGUAGE instead.
            logCurrentLanguage = false;
            api->log(("story_probe: GET_CURRENT_LANGUAGE = " + std::to_string(A::GET_CURRENT_LANGUAGE())).c_str());
        }
        const bool toggleMenu = g_reqToggleMenu.exchange(false) || padMenuEv.toggleMenu;
        if (toggleMenu) appearanceRequest.reset();
        if (toggleMenu && !menuAvailable) set_status("Co-op menu requires the ScriptHook overlay");
        if (menuAvailable && (toggleMenu || menu.IsOpen())) {
            const auto device_label = [&](InputDevice device) -> std::string {
                if (device == InputDevice::None) return tr("device.unassigned", "Unassigned");
                if (device == InputDevice::Keyboard) return tr("device.keyboard", "Keyboard");
                if (hostRouting) {
                    const auto slot = std::find(kControllerSlots.begin(), kControllerSlots.end(), device);
                    if (slot != kControllerSlots.end()) {
                        return trf("device.controller", "Controller {0}", {std::to_string(slot - kControllerSlots.begin() + 1)});
                    }
                }
                const int id = static_cast<int>(device);
                const int number = device == InputDevice::Pad0 ? 1 :
                    (device >= InputDevice::Joy0 && device <= InputDevice::Joy3)
                    ? id - static_cast<int>(InputDevice::Joy0) + 1 : id;
                return trf("device.controller_named", "Controller {0} ({1})", {std::to_string(number), device_name(device, winmmPads)});
            };
            const auto can_assign = [&](std::size_t slot, InputDevice device) {
                if (device == InputDevice::None) return true;
                if (device == primaryPad || !is_device_available(device, padConnected, winmmPads)) return false;
                for (std::size_t other = 0; other < kMaxClones; ++other) {
                    if (other == slot) continue;
                    const auto actor = find_active_clone(clones, other);
                    if ((actor != clones.end() && actor->device == device) ||
                        (!slotPreferences[other].autoAssignDevice && slotPreferences[other].device == device)) return false;
                }
                return true;
            };
            const auto build_view = [&] {
                coop_menu::View view{};
                view.protagonist = hostRouting ? device_label(primaryPad) :
                    primaryPad == InputDevice::None ? tr("device.game_input", "LARP input") : device_label(primaryPad);
                if (hostRouting) {
                    if (protagonistDevice == InputDevice::None) view.protagonist = trf("device.auto", "Auto - {0}", {view.protagonist});
                    else if (!is_device_available(primaryPad, padConnected, winmmPads)) view.protagonist += tr("device.disconnected", " - disconnected");
                    view.protagonistDevices.push_back({static_cast<int>(InputDevice::None), tr("device.automatic", "Automatic"), true});
                    for (const auto device : {InputDevice::Keyboard, InputDevice::Pad0,
                                              InputDevice::Pad1, InputDevice::Pad2, InputDevice::Pad3}) {
                        if (!is_device_available(device, padConnected, winmmPads)) continue;
                        const bool reserved = reserved_for_clone(device);
                        view.protagonistDevices.push_back({static_cast<int>(device),
                            device_label(device) + (reserved ? tr("device.reserved", " - assigned to a clone") : std::string{}), !reserved});
                    }
                }
                view.hasClones = !clones.empty();
                view.cameraAvailable = coopCam.supported && (view.hasClones || dynamicCameraSelected);
                view.cameraSelected = dynamicCameraSelected;
                view.cameraStyle = coopCam.style == CoopCamera::Smart ? tr("camera.smart", "Smart")
                    : coopCam.style == CoopCamera::Aerial ? tr("camera.aerial", "Aerial") : tr("camera.classic", "Classic");
                view.markersEnabled = rules.markers;
                view.audioFrom = rules.audioFrom;
                view.mapScale = rules.mapScale;
                view.rideRecentre = rules.rideRecentre;
                view.steadyLight = rules.steadyLight;
                view.realGuns = rules.realGuns;
                view.friendlyFire = rules.friendlyFire;
                view.unlimitedAmmo = rules.unlimitedAmmo;
                view.autoRevive = rules.autoRevive;
                view.healthBars = static_cast<int>(rules.healthBars);
                view.aimMode = static_cast<int>(rules.aimMode);
                view.splitLayout = secondView.on() ? static_cast<int>(secondView.layout) : 0;
                for (const auto& language : twinport_i18n::kLanguages)
                    if (twinport_i18n::catalog().code() == language.code) view.language = language.name;
                view.borrowingEnabled = borrowingEnabled;
                view.aimAvailable = hasAimedEntity;
                view.clonePickupsEnabled = clonePickupsEnabled;
                view.sharePickupsEnabled = sharePickupsEnabled;
                view.testingEnabled = g_demoEnabled;
                view.testingAvailable = view.testingEnabled && has_main_device() && view.hasClones;
                view.testingTargetIndex = g_demoTarget;
                view.languageGeneration = twinport_i18n::catalog().generation();
                view.testingTarget = g_demoTarget ? trf("menu.clone", "Player {0}", {std::to_string(g_demoTarget + 1)}) : tr("menu.protagonist", "Player 1");
                struct StorySkinDef { std::uint32_t hash; const char* name; };
                static constexpr StorySkinDef kStorySkins[] = {
                    {0xD058819Fu, "Lucia"},
                    {0x2FE5AF54u, "Lucia (Story)"},
                    {0x89F3B0F2u, "Chester"},
                    {0xBF1039AFu, "Shanese"},
                    {0xE71C90BBu, "Vicki"},
                    {0x01D27A98u, "Wyman"},
                    {0x0C5B75FBu, "Nate"},
                    {0x025ABBB7u, "Lori"},
                    {0x3A0E525Du, "Marv"},
                    {0x0F8E1A9Bu, "Jojo"},
                    {0x05CB9F45u, "Glasses"},
                    {0x03114189u, "Cop"},
                    {0x0DAA44C8u, "Security Guard"},
                    {0x0ABDACB9u, "Bouncer"},
                    {0x0C5999DFu, "Bartender"},
                    {0x032E1164u, "Club Dancer"},
                };
                static std::vector<coop_menu::CharacterChoice> cachedStorySkins;
                static std::uint64_t cachedStorySkinsMs = 0;
                if (cachedStorySkins.empty() || tNow - cachedStorySkinsMs >= 10000) {
                    cachedStorySkinsMs = tNow;
                    cachedStorySkins.clear();
                    cachedStorySkins.push_back({0u, trf("character.default", "{0} (Default)",
                        {protagonist_model_name(trainer::ModelOf(player))})});
                    cachedStorySkins.push_back({kPersCharJason, "Jason"});
                    cachedStorySkins.push_back({kPersCharLucia, "Lucia"});
                    if (hasPersChar) {
                        for (const auto& def : kStorySkins) {
                            if (def.hash == kPersCharJason || def.hash == kPersCharLucia) continue;
                            const Ref pc = resolve_perschar(def.hash);
                            if (valid(pc)) {
                                const Ref existingPed = A::_GET_PERSCHAR_PED_INDEX(pc);
                                if (!valid(existingPed) || !same(existingPed, player)) {
                                    cachedStorySkins.push_back({def.hash, def.name});
                                }
                            }
                        }
                    }
                }
                for (std::size_t slot = 0; slot < view.clones.size(); ++slot) {
                    auto& row = view.clones[slot];
                    const auto actor = find_active_clone(clones, slot);
                    row.state = actor != clones.end() ? coop_menu::SlotState::Active :
                        find_pending_clone(slot) != pendingSpawns.end() ? coop_menu::SlotState::Creating :
                        slot_cleaning(slot) ? coop_menu::SlotState::Removing :
                        spawnFailed[slot] ? coop_menu::SlotState::Failed : coop_menu::SlotState::Empty;
                    if (actor != clones.end()) {
                        row.downed = actor->isDowned;
                        const char* weaponName = weapon_display_name(clone_effective_weapon(*actor, hasGetCurWpn, hasHeldWpn));
                        row.weapon = std::strcmp(weaponName, "Unarmed") == 0 ? tr("weapon.unarmed", "Unarmed")
                            : std::strcmp(weaponName, "Weapon") == 0 ? tr("weapon.unknown", "Weapon") : std::string(weaponName);
                        row.weapons = build_clone_weapon_choices(*actor, player, hasHasWeapon, hasGetCurWpn, hasBestWpn, hasHeldWpn);
                        row.character = actor->usesNpcAppearance ? "NPC" : actor->characterName;
                        row.characters = cachedStorySkins;
                    }
                    const auto& preference = slotPreferences[slot];
                    if (preference.autoAssignDevice) {
                        row.assignment = actor != clones.end() ? device_label(actor->device) : tr("device.automatic", "Automatic");
                    } else {
                        row.assignment = device_label(preference.device);
                        if (!is_device_available(preference.device, padConnected, winmmPads)) row.assignment += tr("device.disconnected", " - disconnected");
                    }
                    row.devices.push_back({-1, tr("device.automatic", "Automatic"), true});
                    for (const auto device : {InputDevice::Keyboard, InputDevice::Pad0, InputDevice::Pad1,
                        InputDevice::Pad2, InputDevice::Pad3, InputDevice::Joy0, InputDevice::Joy1,
                        InputDevice::Joy2, InputDevice::Joy3}) {
                        if (!is_device_available(device, padConnected, winmmPads)) continue;
                        const bool available = can_assign(slot, device);
                        auto label = device_label(device);
                        if (!available) label += device == primaryPad ? tr("device.taken_p1", " - player 1") : tr("device.taken", " - in use");
                        row.devices.push_back({static_cast<int>(device), std::move(label), available});
                    }
                    row.devices.push_back({static_cast<int>(InputDevice::None), tr("device.unassigned", "Unassigned"), true});
                }
                return view;
            };
            const auto apply_menu_action = [&](shvi::ui::Action action) {
                const auto command = menu.Handle(action);
                if (!command) return;
                switch (command->operation) {
                    case coop_menu::Operation::Create:
                        if (request_create(command->slot)) set_status("Creating clone...");
                        break;
                    case coop_menu::Operation::Remove:
                        request_remove(command->slot);
                        break;
                    case coop_menu::Operation::Revive: {
                        const auto actor = find_active_clone(clones, command->slot);
                        if (actor != clones.end()) revive_clone(*actor, player, false);
                        break;
                    }
                    case coop_menu::Operation::ReviveAll:
                        for (auto& c : clones) if (c.isDowned) revive_clone(c, player, false);
                        break;
                    case coop_menu::Operation::ToggleFriendlyFire:
                        rules.friendlyFire = g_friendlyFire = !rules.friendlyFire;
                        for (const auto& c : clones) lock_clone_ai(c.actor, player, c.usesNpcAppearance);
                        save_rules();
                        break;
                    case coop_menu::Operation::ToggleAmmo:
                        rules.unlimitedAmmo = !rules.unlimitedAmmo;
                        save_rules();
                        break;
                    case coop_menu::Operation::CycleAudio:
                        rules.audioFrom = (rules.audioFrom + 1) % 3;
                        save_rules();
                        break;
                    case coop_menu::Operation::SetMapScale:
                        rules.mapScale = std::clamp(static_cast<int>(command->slot), 50, 150);
                        save_rules();
                        break;
                    case coop_menu::Operation::ToggleRideRecentre:
                        rules.rideRecentre = !rules.rideRecentre;
                        save_rules();
                        break;
                    case coop_menu::Operation::ToggleSteadyLight:
                        rules.steadyLight = !rules.steadyLight;
                        save_rules();
                        break;
                    case coop_menu::Operation::ToggleRealGuns:
                        rules.realGuns = !rules.realGuns;
                        save_rules();
                        break;
                    case coop_menu::Operation::ToggleRevive:
                        rules.autoRevive = !rules.autoRevive;
                        save_rules();
                        break;
                    case coop_menu::Operation::CycleHealthBars:
                        rules.healthBars = coop_health::next(rules.healthBars);
                        save_rules();
                        break;
                    case coop_menu::Operation::CycleAimMode:
                        rules.aimMode = coop_aim::next(rules.aimMode);
                        save_rules();
                        break;
                    case coop_menu::Operation::SwapSplit:
                        secondView.swap_layout();
                        break;
                    case coop_menu::Operation::Assign: {
                        const bool automatic = command->device == -1;
                        const auto device = automatic ? InputDevice::None : static_cast<InputDevice>(command->device);
                        if (!can_assign(command->slot, device)) break;
                        slotPreferences[command->slot] = {device, automatic};
                        if (hostRouting && !save_input_preferences(protagonistDevice, slotPreferences)) {
                            set_status("The device assignment could not be saved");
                        } else if (hostRouting) {
                            fileProtagonist = protagonistDevice;
                            filePreferences = slotPreferences;
                        }
                        const auto actor = find_active_clone(clones, command->slot);
                        if (actor != clones.end()) {
                            actor->device = device;
                            actor->lastTaskHdgRad = -10.0f;
                            if (device != InputDevice::None) {
                                const auto id = static_cast<int>(device);
                                prevJump[id] = prevVehToggle[id] = prevWeaponCycle[id] = true;
                            }
                        }
                        menu.Handle(shvi::ui::Action::Back);
                        break;
                    }
                    case coop_menu::Operation::AssignProtagonist: {
                        const auto device = static_cast<InputDevice>(command->device);
                        if (!hostRouting || (device != InputDevice::None &&
                            (reserved_for_clone(device) || !is_device_available(device, padConnected, winmmPads)))) break;
                        protagonistDevice = device;
                        if (!save_input_preferences(protagonistDevice, slotPreferences)) {
                            set_status("The device assignment could not be saved");
                        } else {
                            fileProtagonist = protagonistDevice;
                            filePreferences = slotPreferences;
                        }
                        if (g_demoTarget) set_demo_target(0);
                        primaryPad = resolve_protagonist();
                        for (auto& actor : clones) {
                            if (actor.device != primaryPad) continue;
                            actor.device = InputDevice::None;
                            actor.lastTaskHdgRad = -10.0f;
                        }
                        menu.Handle(shvi::ui::Action::Back);
                        break;
                    }
                    case coop_menu::Operation::Reunite:
                        g_reqBring.store(true);
                        break;
                    case coop_menu::Operation::Camera:
                        g_reqToggleCam.store(true);
                        break;
                    case coop_menu::Operation::CameraStyle:
                        coopCam.style = (coopCam.style + 1) % 3;
                        rules.cameraStyle = coopCam.style;
                        save_rules();
                        break;
                    case coop_menu::Operation::ToggleMarkers:
                        rules.markers = !rules.markers;
                        save_rules();
                        break;
                    case coop_menu::Operation::Transfer:
                        if (!clones.empty() && has_main_device()) {
                            const auto next = next_demo_target(g_demoTarget, clones);
                            if (set_demo_target(next)) {
                                const auto device = static_cast<int>(primaryPad);
                                prevJump[device] = prevVehToggle[device] = prevWeaponCycle[device] = true;
                                update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
                            }
                        }
                        break;
                    case coop_menu::Operation::SetTestingTarget: {
                        if (!g_demoEnabled || !has_main_device()) break;
                        const std::size_t wanted = command->slot;
                        if (wanted > 0 && find_active_clone(clones, wanted - 1) == clones.end()) break;
                        if (set_demo_target(wanted)) {
                            const auto device = static_cast<int>(primaryPad);
                            prevJump[device] = prevVehToggle[device] = prevWeaponCycle[device] = true;
                            update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
                        }
                        break;
                    }
                    case coop_menu::Operation::ToggleAppearance:
                        borrowingEnabled = !borrowingEnabled;
                        break;
                    case coop_menu::Operation::CopyWeaponsToClone: {
                        const auto actor = find_active_clone(clones, command->slot);
                        if (actor == clones.end()) break;
                        const int count = copy_weapons_from_protagonist(
                            player, *actor, tNow, hasGiveWpnCol, hasHasWeapon, hasSetWeapon,
                            hasGetCurWpn, hasBestWpn, hasHeldWpn, hasWpnGroup, hasSetAmmoByType, hasRecAmmo, hasRefill);
                        char msg[96];
                        if (count > 0) {
                            std::snprintf(msg, sizeof(msg), "Copied loadout (%d weapon(s)) to Clone %zu", count, command->slot + 1);
                        } else {
                            std::snprintf(msg, sizeof(msg), "Granted Jason loadout to Clone %zu", command->slot + 1);
                        }
                        set_status(msg);
                        break;
                    }
                    case coop_menu::Operation::CopyWeaponsToAll: {
                        int totalClones = 0;
                        int lastCount = 0;
                        for (auto& actor : clones) {
                            lastCount = copy_weapons_from_protagonist(
                                player, actor, tNow, hasGiveWpnCol, hasHasWeapon, hasSetWeapon,
                                hasGetCurWpn, hasBestWpn, hasHeldWpn, hasWpnGroup, hasSetAmmoByType, hasRecAmmo, hasRefill);
                            ++totalClones;
                        }
                        if (totalClones > 0) {
                            char msg[96];
                            if (lastCount > 0) {
                                std::snprintf(msg, sizeof(msg), "Copied loadout to %d clone(s)", totalClones);
                            } else {
                                std::snprintf(msg, sizeof(msg), "Granted Jason loadout to %d clone(s)", totalClones);
                            }
                            set_status(msg);
                        }
                        break;
                    }
                    case coop_menu::Operation::CycleCloneWeapon: {
                        const auto actor = find_active_clone(clones, command->slot);
                        if (actor == clones.end()) break;
                        cycle_clone_weapon(*actor, command->slot + 1, hasGiveWpnCol, hasHasWeapon, hasSetWeapon,
                                           hasGetCurWpn, hasBestWpn, hasHeldWpn);
                        break;
                    }
                    case coop_menu::Operation::SetCloneWeapon: {
                        const auto actor = find_active_clone(clones, command->slot);
                        if (actor == clones.end()) break;
                        set_clone_weapon(*actor, command->slot + 1, command->hash, tNow, hasGiveWpnCol, hasSetWeapon,
                                         hasBestWpn, hasSetAmmoByType, hasRecAmmo, hasRefill);
                        break;
                    }
                    case coop_menu::Operation::ToggleClonePickups:
                        clonePickupsEnabled = !clonePickupsEnabled;
                        set_status(clonePickupsEnabled ? "Clone ground pickups: On" : "Clone ground pickups: Off");
                        break;
                    case coop_menu::Operation::ToggleSharePickups:
                        sharePickupsEnabled = !sharePickupsEnabled;
                        set_status(sharePickupsEnabled ? "Clone pickups shared with team" : "Clone pickups kept by clone only");
                        break;
                    case coop_menu::Operation::SetCloneCharacter: {
                        const auto actor = find_active_clone(clones, command->slot);
                        if (actor == clones.end() || find_pending_clone(command->slot) != pendingSpawns.end()) break;
                        if (command->hash == kPersCharJason || command->hash == kPersCharLucia) {
                            if (storySwap || slot_cleaning(command->slot) || !can_release_actor(*actor) ||
                                !hasInVeh || A::IS_PED_IN_ANY_VEHICLE(actor->actor, false, false, true)) {
                                set_status("Character change unavailable");
                                break;
                            }
                            const auto model = command->hash == kPersCharJason ? kModelJason : kModelLucia;
                            if (actor->independentModel == model) break;
                            PendingSpawn spawn{};
                            spawn.slotId = command->slot;
                            spawn.recipient = actor->actor;
                            spawn.model = model;
                            pendingSpawns.push_back(std::move(spawn));
                            set_status("Loading character...");
                            break;
                        }
                        if (command->hash == 0u) {
                            if (!valid(actor->persChar) && !actor->usesNpcAppearance && !actor->independentModel) {
                                set_status("Already using default Jason clone");
                                break;
                            }
                            if (request_remove(command->slot, true)) set_status("Resetting clone to default...");
                            break;
                        }
                        if (!hasPersChar || slot_cleaning(command->slot) || !can_release_actor(*actor)) {
                            set_status("Story character change unavailable");
                            break;
                        }
                        if (hasInVeh && A::IS_PED_IN_ANY_VEHICLE(actor->actor, false, false, true)) {
                            set_status("Leave the vehicle before changing character");
                            break;
                        }
                        const Vec3 pos = A::GET_ENTITY_COORDS(actor->actor, true);
                        if (!finite(pos)) break;
                        const Ref pc = resolve_perschar(command->hash);
                        if (!valid(pc)) {
                            set_status("Character is not registered at this story point");
                            break;
                        }
                        if (storySwap) {
                            set_status("A character change is already in progress");
                            break;
                        }
                        const Ref before = A::_GET_PERSCHAR_PED_INDEX(pc);
                        if (!dispatched() || (valid(before) && A::DOES_ENTITY_EXIST(before))) {
                            set_status("Character already in use");
                            break;
                        }
                        if (!dispatched()) break;
                        constexpr bool existed = false;
                        A::_FORCE_SPAWN_PERSCHAR(pc);
                        const Ref ped = A::_GET_PERSCHAR_PED_INDEX(pc);
                        if (!valid(ped) || !A::DOES_ENTITY_EXIST(ped) || same(ped, player) || is_already_tracked(ped)) {
                            set_status("Character already in use or could not spawn");
                            break;
                        }
                        std::string chosenName = "Story Character";
                        static constexpr struct { std::uint32_t h; const char* n; } kNames[] = {
                            {0xD058819Fu, "Lucia"}, {0x2FE5AF54u, "Lucia"}, {0x89F3B0F2u, "Chester"},
                            {0xBF1039AFu, "Shanese"}, {0xE71C90BBu, "Vicki"}, {0x01D27A98u, "Wyman"},
                            {0x0C5B75FBu, "Nate"}, {0x025ABBB7u, "Lori"}, {0x3A0E525Du, "Marv"},
                            {0x0F8E1A9Bu, "Jojo"}, {0x05CB9F45u, "Glasses"}, {0x03114189u, "Cop"},
                            {0x0DAA44C8u, "Security Guard"}, {0x0ABDACB9u, "Bouncer"},
                            {0x0C5999DFu, "Bartender"}, {0x032E1164u, "Club Dancer"},
                        };
                        for (const auto& e : kNames) { if (e.h == command->hash) { chosenName = e.n; break; } }

                        storySwap = StorySwap{command->slot, actor->actor, pc, ped, !existed,
                            existed ? A::GET_ENTITY_COORDS(ped, true) : Vec3{}, chosenName, command->hash, tNow};
                        A::SET_ENTITY_COORDS(ped, Vec3{pos.x + 1.2f, pos.y, pos.z}, false, false, false, false, -1.0f);
                        set_status(("Checking " + chosenName + "...").c_str());
                        break;
                    }
                    case coop_menu::Operation::BorrowQuickNearest: {
                        const auto actor = find_active_clone(clones, command->slot);
                        if (actor == clones.end()) break;
                        appearanceRequest = AppearanceRequest{command->slot, actor->actor, false, 0, {}, true};
                        appearanceMessage.clear();
                        menu.SetOpen(false);
                        break;
                    }
                    case coop_menu::Operation::BorrowNearby:
                    case coop_menu::Operation::BorrowAimed: {
                        const auto actor = find_active_clone(clones, command->slot);
                        const bool aimed = command->operation == coop_menu::Operation::BorrowAimed;
                        if (actor == clones.end() || (aimed && !hasAimedEntity)) break;
                        appearanceRequest = AppearanceRequest{command->slot, actor->actor, aimed, 0, {}, false};
                        appearanceMessage.clear();
                        appearanceConfirm.wasDown = true;
                        appearanceCancel.wasDown = true;
                        appearancePrev.wasDown = true;
                        appearanceNext.wasDown = true;
                        padMenu.reset_edges();
                        menu.SetOpen(false);
                        break;
                    }
                }
                menu.Update(build_view());
            };

            menu.Update(build_view());
            if (toggleMenu) {
                while (g_menuInput.Pop() != shvi::ui::Action::None) {}
                menu.Handle(shvi::ui::Action::Open);
                padMenu.reset_edges();
            }
            g_menuOpen.store(menu.IsOpen());
            if (menu.IsOpen()) {
                if (!g_keyboardRegistered) {
                    constexpr shvi::ui::Action actions[] = {shvi::ui::Action::Up, shvi::ui::Action::Down,
                        shvi::ui::Action::Select, shvi::ui::Action::Back};
                    for (std::size_t key = 0; key < menuKeys.size(); ++key) {
                        if (menuKeys[key].pressed()) apply_menu_action(actions[key]);
                    }
                } else {
                    for (auto action = g_menuInput.Pop(); action != shvi::ui::Action::None && menu.IsOpen();
                         action = g_menuInput.Pop()) apply_menu_action(action);
                }
                // Controller navigation for Co-op menu (D-Pad / Left Stick, A/Cross = Select, B/Circle = Back)
                if (menu.IsOpen() && !toggleMenu) {
                    if (padMenuEv.up) apply_menu_action(shvi::ui::Action::Up);
                    if (padMenuEv.down && menu.IsOpen()) apply_menu_action(shvi::ui::Action::Down);
                    if (padMenuEv.select && menu.IsOpen()) apply_menu_action(shvi::ui::Action::Select);
                    if (padMenuEv.back && menu.IsOpen()) apply_menu_action(shvi::ui::Action::Back);
                }
                g_menuOpen.store(menu.IsOpen());
                if (menu.IsOpen()) {
                    if (canSuppressMenuControls && !menu.IsOnTestingPage()) shvi::vi::DisableMenuControls();
                    shvi::ui::Submit(menuRenderer, menu.Layout());
                }
            }
        }
        const bool testingLiveControl = menu.IsOpen() && menu.IsOnTestingPage();
        const bool menuBlocksGameplay = menu.IsOpen() && !testingLiveControl;
        // Buttons still held when the menu closes (B, A, RB + D-Pad Right, Enter) must not reach the game or a clone.
        if (menuWasBlocking && !menuBlocksGameplay) {
            menuReleaseGuard = true;
            std::fill(std::begin(prevJump), std::end(prevJump), true);
            std::fill(std::begin(prevVehToggle), std::end(prevVehToggle), true);
            std::fill(std::begin(prevWeaponCycle), std::end(prevWeaponCycle), true);
            std::fill(std::begin(prevInteract), std::end(prevInteract), true);
        }
        menuWasBlocking = menuBlocksGameplay;
        if (menuReleaseGuard) {
            bool held = key_down(shvi::ui::vk::Return) || key_down(shvi::ui::vk::Back) || key_down(kVkF8);
            for (int s = 0; s < 4; ++s) held |= padConnected[s] && padStates[s].Gamepad.wButtons != 0;
            for (int j = 0; j < kMaxWinMmPads; ++j) held |= winmmPads[j].connected && winmmPads[j].state.dwButtons != 0;
            menuReleaseGuard = held;
        }
        const bool muteForMenu = menuBlocksGameplay || menuReleaseGuard;

        if (g_reqCycleDemo.exchange(false) && g_demoEnabled) {
            if (clones.empty() || !has_main_device()) {
                set_status("Input transfer requires an active clone and an assigned main device");
            } else {
                const auto next = next_demo_target(g_demoTarget, clones);
                if (set_demo_target(next)) {
                    // Ignore a held jump/enter button until it is released after a handoff.
                    const auto device = static_cast<int>(primaryPad);
                    prevJump[device] = true;
                    prevVehToggle[device] = true;
                    prevWeaponCycle[device] = true;
                    update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
                }
            }
        }
        if (hostRouting) {
            const bool anyCloneUsesKeyboard = std::any_of(clones.begin(), clones.end(), [](const CloneSlot& c) {
                return c.device == InputDevice::Keyboard;
            });
            if (anyCloneUsesKeyboard || protagonistDevice != InputDevice::None) {
                autoProtUsesKeyboard = false;
            } else if (!muteForMenu && !g_demoTarget && !appearanceRequest) {
                if (pad_gameplay_active(primaryPad, padStates, padConnected)) {
                    autoProtUsesKeyboard = false;
                } else if (keyboard_gameplay_active()) {
                    autoProtUsesKeyboard = true;
                }
            }

            auto route = coop_input::Route::Muted;
            if (!muteForMenu && !g_demoTarget) {
                if (primaryPad == InputDevice::Keyboard || autoProtUsesKeyboard) {
                    route = coop_input::Route::Keyboard;
                } else {
                    const auto slot = std::find(kControllerSlots.begin(), kControllerSlots.end(), primaryPad);
                    if (slot != kControllerSlots.end()) {
                        route = static_cast<coop_input::Route>(
                            static_cast<std::uint32_t>(coop_input::Route::Controller1) + (slot - kControllerSlots.begin()));
                    }
                }
            }
            // A second controller can join at any moment: its Start must not reach the game (pause menu)
            // in the frames before the plugin sees it, so only the protagonist's controller is passed on.
            // With the keyboard route every controller is a spare one (a stray mouse click used to reopen this gap).
            const std::uint32_t own = route >= coop_input::Route::Controller1
                ? static_cast<std::uint32_t>(route) - static_cast<std::uint32_t>(coop_input::Route::Controller1) : 4u;
            bool spareController = false;
            for (std::uint32_t pad = 0; pad < 4; ++pad) spareController |= pad != own && padConnected[pad];
            const bool solo = clones.empty() && pendingSpawns.empty() && !muteForMenu && !g_demoTarget && !spareController;
            inputBridge.SetRoute(solo ? coop_input::Route::Legacy : route);
        }

        // Host-only device reassignment per clone (Ctrl+7 -> C1, Ctrl+8 -> C2, Ctrl+9 -> C3)
        std::atomic<bool>* cycleReqs[3] = {&g_reqCycleDev1, &g_reqCycleDev2, &g_reqCycleDev3};
        for (int idx = 0; idx < 3; ++idx) {
            if (cycleReqs[idx]->exchange(false) && !g_demoEnabled) {
                const auto clone = find_active_clone(clones, idx);
                if (clone == clones.end()) {
                    set_status("Create that clone before assigning its device");
                    continue;
                }
                const auto index = static_cast<int>(clone - clones.begin());
                const auto next = cycle_device_for_clone(clones, index, padConnected, winmmPads, primaryPad);
                clone->device = next;
                clone->lastTaskHdgRad = -10.0f;
                slotPreferences[idx] = {next, false};
                update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
            }
        }

        // The other protagonist's own ped, asked in the two ways the game has: whoever is not player 1.
        const auto real_partner = [&](std::uint64_t model) -> Ref {
            static const bool hasSecond = has("VI_GET_SECONDARY_PLAYER_PED");
            Ref found[2]{};
            if (hasSecond) found[0] = A::VI_GET_SECONDARY_PLAYER_PED();
            if (hasPersChar) {
                const Ref pc = resolve_perschar(model == kModelLucia ? kPersCharLucia : kPersCharJason);
                if (valid(pc)) found[1] = A::_GET_PERSCHAR_PED_INDEX(pc);
            }
            Ref best{};
            std::uint64_t models[2]{};
            for (int k = 0; k < 2; ++k) {
                const Ref p = found[k];
                if (!valid(p) || !A::DOES_ENTITY_EXIST(p) || same(p, player) || !A::IS_ENTITY_A_PED(p)) continue;
                models[k] = trainer::ModelOf(p);
                if (models[k] == trainer::ModelOf(player)) continue;
                if (models[k] == model) return p;
                if (k == 0) best = p;  // the game's own answer, whatever they wear or drive just now
            }
            static std::uint64_t told[2]{1, 1};
            if (told[0] != models[0] || told[1] != models[1]) {
                told[0] = models[0], told[1] = models[1];
                char line[200];
                std::snprintf(line, sizeof(line), "story_probe: other protagonist: second ped model %016llX, character ped model %016llX, player %016llX",
                              static_cast<unsigned long long>(models[0]), static_cast<unsigned long long>(models[1]),
                              static_cast<unsigned long long>(trainer::ModelOf(player)));
                api->log(line);
            }
            return best;
        };
        tryPartner.poll(tNow);
        tryRespawn.poll(tNow);
        tryNear.poll(tNow);
        for (auto& c : clones)
            if (c.pinnedUntilMs && (storyScene || tNow >= c.pinnedUntilMs)) unpin(c);
        tryTalk.poll(tNow);
        if (realAgainAtMs && tNow >= realAgainAtMs && !storyScene) {
            realAgainAtMs = 0;
            if (!wantReal && !storySwap) wantReal = realAgainSlot;
        }
        if (wantReal && !tryPartner.allowed()) wantReal.reset();
        if (wantReal && !storySwap && !storyScene) {
            const std::size_t slot = *wantReal;
            wantReal.reset();
            const auto target = find_active_clone(clones, slot);
            const Ref other = target != clones.end() ? real_partner(target->independentModel) : Ref{};
            const Vec3 at = target != clones.end() ? A::GET_ENTITY_COORDS(target->actor, true) : Vec3{NAN, NAN, NAN};
            const Vec3 me = A::GET_ENTITY_COORDS(player, true);
            // Far from the story's own, there is no such character to take, or only one kept hidden. The game's
            // character service makes them where we ask, with their clothes and hair.
            bool called = false;
            if ((personaNext || !valid(other)) && hasPersChar && personaTries < 3 && target != clones.end() && finite(at) &&
                !(hasInVeh && A::IS_PED_IN_ANY_VEHICLE(target->actor, false, false, true)) && tryRespawn.allowed()) {
                const std::uint32_t hash = target->independentModel == kModelLucia ? kPersCharLucia : kPersCharJason;
                const Ref pc = resolve_perschar(hash);
                const Ref old = valid(pc) ? A::_GET_PERSCHAR_PED_INDEX(pc) : Ref{};
                const bool exists = valid(old) && A::DOES_ENTITY_EXIST(old);
                if (valid(pc) && !(exists && (same(old, player) || is_already_tracked(old)))) {
                    tryRespawn.begin(tNow);
                    if (exists && !personaCalled && hasDespawnPers) {
                        A::_FORCE_DESPAWN_PERSCHAR(pc);
                        ++personaTries;
                        personaNext = personaCalled = true;
                        realAgainAtMs = tNow + 700, realAgainSlot = slot;
                        api->log("story_probe: the hidden protagonist sent away, to be called again");
                        called = true;
                    } else {
                        ++personaTries;
                        personaNext = false;
                        personaCalled = true;
                        if (!exists) A::_FORCE_SPAWN_PERSCHAR(pc);
                        const Ref ped = A::_GET_PERSCHAR_PED_INDEX(pc);
                        const bool here = valid(ped) && A::DOES_ENTITY_EXIST(ped) && !same(ped, player);
                        char line[160];
                        std::snprintf(line, sizeof(line), "story_probe: protagonist called by the character service: %s (model %016llX, wanted %016llX)",
                                      here ? "here" : "not yet", here ? static_cast<unsigned long long>(trainer::ModelOf(ped)) : 0ull,
                                      static_cast<unsigned long long>(target->independentModel));
                        api->log(line);
                        if (here) {
                            StorySwap swap{slot, target->actor, pc, ped, true, Vec3{}, protagonist_model_name(target->independentModel), hash, tNow};
                            swap.persona = true;
                            A::SET_ENTITY_COORDS(ped, Vec3{at.x + 1.2f, at.y, at.z}, false, false, false, false, -1.0f);
                            storySwap = std::move(swap);
                        } else {
                            realAgainAtMs = tNow + 1500, realAgainSlot = slot;
                        }
                        called = true;
                    }
                }
            }
            const char* no = called ? "called by the character service" : target == clones.end() || !finite(at) ? "no player"
                : !valid(other) || !A::DOES_ENTITY_EXIST(other) || same(other, player) ? "no second protagonist"
                : is_already_tracked(other) ? "already a player"
                : hasIsDead && A::IS_ENTITY_DEAD(other) ? "dead"
                : hasInVeh && (A::IS_PED_IN_ANY_VEHICLE(other, false, false, true) ||
                               A::IS_PED_IN_ANY_VEHICLE(target->actor, false, false, true)) ? "in a vehicle" : nullptr;
            // Already with player 1 (met in free roam, or a mission together): played from there, and left there.
            Vec3 home = no ? Vec3{} : A::GET_ENTITY_COORDS(other, true);
            if (!no && (!finite(home) || dist_sq(home, me) < 150.0f * 150.0f)) home = Vec3{NAN, NAN, NAN};
            if (no && std::strcmp(no, "in a vehicle") == 0) wantReal = slot;  // once out of it
            if (realAnswer != (no ? no : "asked")) {
                realAnswer = no ? no : "asked";
                char line[160];
                std::snprintf(line, sizeof(line), "story_probe: real protagonist for player %zu: %s", slot + 2, realAnswer.c_str());
                api->log(line);
            }
            if (!no) {
                StorySwap swap{slot, target->actor, Ref{}, other, false, home, protagonist_model_name(target->independentModel), 0, tNow};
                swap.borrowed = true;
                swap.wasVisible = !hasIsVisible || A::IS_ENTITY_VISIBLE(other);
                tryPartner.begin(tNow);
                if (hasFreeze) A::FREEZE_ENTITY_POSITION(other, false);
                if (hasSetVisible) A::SET_ENTITY_VISIBLE(other, true);
                A::SET_ENTITY_COORDS(other, Vec3{at.x + 1.2f, at.y, at.z}, false, false, false, false, -1.0f);
                storySwap = std::move(swap);
            }
        }
        if (storySwap) {
            auto& swap = *storySwap;
            const auto target = find_active_clone(clones, swap.slot);
            const bool gone = !valid(swap.ped) || !A::DOES_ENTITY_EXIST(swap.ped);
            // The game hides them again for a while after they are called: shown until they stay.
            const bool hidden = !gone && hasIsVisible && !A::IS_ENTITY_VISIBLE(swap.ped);
            const bool insist = (swap.borrowed || swap.persona) && hidden && tNow - swap.startMs < (swap.persona ? 7000u : 3500u) && target != clones.end();
            if (insist) {
                swap.visibleTicks = 0;
                if (hasFreeze) A::FREEZE_ENTITY_POSITION(swap.ped, false);
                if (hasSetVisible) A::SET_ENTITY_VISIBLE(swap.ped, true);
                const Vec3 to = A::GET_ENTITY_COORDS(target->actor, true), at = A::GET_ENTITY_COORDS(swap.ped, true);
                if (finite(to) && (!finite(at) || dist_sq(at, to) > 5.0f * 5.0f))
                    A::SET_ENTITY_COORDS(swap.ped, Vec3{to.x + 1.2f, to.y, to.z}, false, false, false, false, -1.0f);
            }
            const char* refused = target == clones.end() || !same(target->actor, swap.oldActor) ? "cancelled"
                : gone ? "gone" : hidden && !insist ? "hidden by the story" : nullptr;
            char line[160];
            if (refused) {
                // Only undo what we did: despawn a character we spawned, put a story one back where it stood.
                if (!gone) {
                    if (swap.borrowed) { if (!same(swap.ped, player)) give_back(swap.ped, swap.home, swap.wasVisible, 0, 0); }
                    else if (swap.spawnedByUs && hasDespawnPers) A::_FORCE_DESPAWN_PERSCHAR(swap.pc);
                    else if (!swap.spawnedByUs) A::SET_ENTITY_COORDS(swap.ped, swap.home, false, false, false, false, -1.0f);
                }
                std::snprintf(line, sizeof(line), "story_probe: story character %s refused (%s), player %zu keeps their character",
                              swap.name.c_str(), refused, swap.slot + 2);
                api->log(line);
                // For a later independent P2 ped with this look: the character's model and outfit (read only).
                if (!gone && !swap.borrowed && has("_GET_PERSCHAR_MODEL_NAME") && has("_GET_PERSCHAR_OUTFIT")) {
                    std::snprintf(line, sizeof(line), "story_probe: %s model 0x%08X outfit 0x%08X ped model 0x%08X, player model 0x%08X",
                                  swap.name.c_str(), A::_GET_PERSCHAR_MODEL_NAME(swap.hash), A::_GET_PERSCHAR_OUTFIT(swap.hash),
                                  static_cast<unsigned>(A::GET_ENTITY_MODEL(swap.ped)), static_cast<unsigned>(A::GET_ENTITY_MODEL(player)));
                    api->log(line);
                }
                if (swap.persona) {
                    if (personaTries < 3) realAgainAtMs = tNow + 3000, realAgainSlot = swap.slot;
                } else if (!swap.borrowed) set_status((swap.name + " is not playable at this point of the story").c_str());
                else if (++realRefusals < 5) {
                    personaNext = hidden;
                    realAgainAtMs = tNow + (hidden && personaTries < 3 ? 500 : 8000), realAgainSlot = swap.slot;
                }
                storySwap.reset();
            } else if (++swap.visibleTicks >= 20 && tNow - swap.startMs >= 750) {
                const Ref ped = swap.ped;
                const Vec3 pos = A::GET_ENTITY_COORDS(target->actor, true);
                CloneSlot replacement{};
                replacement.actor = ped;
                replacement.slotId = target->slotId;
                replacement.persChar = swap.pc;
                replacement.characterName = swap.name;
                replacement.usesNpcAppearance = false;
                replacement.device = target->device;
                replacement.extraWeapons = target->extraWeapons;
                replacement.lastEquippedWeapon = target->lastEquippedWeapon;
                replacement.weaponIdx = target->weaponIdx;
                replacement.storyCheckUntilMs = tNow + 5000;
                if (swap.persona) {
                    replacement.independentModel = target->independentModel;
                    replacement.savedGuns = true;
                }
                if (swap.borrowed) {
                    replacement.borrowed = true;
                    replacement.borrowedVisible = swap.wasVisible;
                    replacement.borrowedHome = swap.home;
                    replacement.independentModel = target->independentModel;
                    if (hasGetRelGroup) replacement.npcRelationship = A::GET_PED_RELATIONSHIP_GROUP_HASH(ped);
                    if (has("GET_PED_RELATIONSHIP_GROUP_DEFAULT_HASH"))
                        replacement.npcDefaultRelationship = A::GET_PED_RELATIONSHIP_GROUP_DEFAULT_HASH(ped);
                }
                lock_clone_ai(ped, player, !swap.borrowed && !swap.persona);
                clear_npc_behavior(ped);
                if (finite(pos)) A::SET_ENTITY_COORDS(ped, pos, false, false, false, false, -1.0f);
                if (hasStand) A::TASK_STAND_STILL(ped, -1);
                // The real one keeps the weapons they own; the starter weapons only for empty pockets.
                if ((swap.borrowed || swap.persona) && !collect_ped_weapons(ped, hasHasWeapon, hasGetCurWpn, hasBestWpn, hasHeldWpn).empty()) {
                    replacement.armed = true;
                    replacement.lastEquippedWeapon = 0;
                    replacement.weaponIdx = -1;
                } else {
                    arm_clone(replacement, hasGiveWpnCol);
                }
                release_actor(*target, false);
                *target = replacement;
                std::snprintf(line, sizeof(line), "Clone %zu is now %s", swap.slot + 1, swap.name.c_str());
                set_status(line);
                api->log(line);
                storySwap.reset();
            }
        }
        // The real partner, when the story takes them (hidden, or sent away): player 2 goes on as a copy. A copy
        // takes the real one's place again once they stand beside player 1, in a mission or out of one.
        if (!storyScene && !storySwap && tNow >= nextPartnerLookMs) {
            nextPartnerLookMs = tNow + 500;
            for (auto& c : clones) {
                if (c.borrowed && c.storyCheckUntilMs == 0) {
                    const Vec3 at = A::GET_ENTITY_COORDS(c.actor, true);
                    const bool lost = (hasIsVisible && !A::IS_ENTITY_VISIBLE(c.actor)) || !finite(at) || at.z > 1500.0f;
                    // Hidden where they stand: shown again. The story takes them back only by sending them away.
                    if (lost && finite(at) && at.z <= 1500.0f && hasSetVisible && c.guardFixes < 12) {
                        ++c.guardFixes;
                        A::SET_ENTITY_VISIBLE(c.actor, true);
                        if (hasFreeze) A::FREEZE_ENTITY_POSITION(c.actor, false);
                        c.lostSinceMs = 0;
                    } else if (!lost) c.lostSinceMs = 0;
                    else if (!c.lostSinceMs) c.lostSinceMs = tNow;
                    else if (tNow - c.lostSinceMs >= 1500) {
                        c.borrowedTaken = true;
                        api->log("story_probe: the story took the real partner back, player goes on as a copy");
                        request_remove(c.slotId, true);
                        break;
                    }
                } else if (!c.borrowed && !valid(c.persChar) && c.independentModel && c.independentModel != trainer::ModelOf(player) && !wantReal && tryPartner.allowed() && !c.isDowned) {
                    const Ref other = real_partner(c.independentModel);
                    if (!valid(other) || is_already_tracked(other) || (hasIsVisible && !A::IS_ENTITY_VISIBLE(other))) continue;
                    const Vec3 at = A::GET_ENTITY_COORDS(other, true), me = A::GET_ENTITY_COORDS(player, true);
                    if (finite(at) && finite(me) && dist_sq(at, me) < 40.0f * 40.0f) {
                        wantReal = c.slotId;
                        nextPartnerLookMs = tNow + 5000;
                    }
                }
            }
        }
        // A story character that the game hides right after the change: back to the Jason clone.
        for (auto& c : clones) {
            if ((!valid(c.persChar) && !c.borrowed) || c.storyCheckUntilMs == 0) continue;
            if (storyScene || tNow >= c.storyCheckUntilMs) { c.storyCheckUntilMs = 0; continue; }
            if (!hasIsVisible || A::IS_ENTITY_VISIBLE(c.actor)) continue;
            const std::size_t slot = c.slotId;
            char line[160];
            std::snprintf(line, sizeof(line), "story_probe: story character %s hidden after the change, player %zu goes back to a copy",
                          c.characterName.c_str(), slot + 2);
            api->log(line);
            set_status((c.characterName + " is not playable at this point of the story").c_str());
            c.storyCheckUntilMs = 0;
            request_remove(slot, true);
            break;
        }
        const auto can_use_skin = [&](Ref npc) {
            return is_owned_clone(npc, player) && !is_already_tracked(npc) &&
                std::none_of(retiredActors.begin(), retiredActors.end(), [npc](Ref retired) { return same(npc, retired); }) &&
                (!hasHumanPed || A::IS_PED_HUMAN(npc)) &&
                (!hasMissionCheck || !A::IS_ENTITY_A_MISSION_ENTITY(npc)) &&
                (!hasIsDead || !A::IS_ENTITY_DEAD(npc)) &&
                (!hasInVeh || !A::IS_PED_IN_ANY_VEHICLE(npc, false, false, true));
        };
        std::optional<AppearanceRequest> confirmedAppearance;
        if (appearanceRequest) {
            const auto target = find_active_clone(clones, appearanceRequest->slot);
            if (target == clones.end() || !same(target->actor, appearanceRequest->recipient)) {
                appearanceRequest.reset();
            } else if (appearanceRequest->immediate) {
                confirmedAppearance = appearanceRequest;
            } else {
                const bool cancel = appearanceCancel.pressed() || padMenuEv.back;
                const bool confirm = appearanceConfirm.pressed() || padMenuEv.select;
                const bool prevNpc = appearancePrev.pressed() || padMenuEv.left;
                const bool nextNpc = appearanceNext.pressed() || padMenuEv.right;
                if (cancel) {
                    appearanceRequest.reset();
                } else {
                    // Build sorted candidate list within 25 m so the player can visually preview & cycle NPCs
                    constexpr float skinRadius = 25.0f;
                    const Vec3 cposRef = A::GET_ENTITY_COORDS(target->actor, true);
                    std::vector<std::pair<float, Ref>> candidates;
                    if (!appearanceRequest->aimed && finite(cposRef)) {
                        const std::vector<Ref> peds = world_peds();
                        const int total = static_cast<int>(peds.size());
                        for (int k = 0; k < total && k < static_cast<int>(peds.size()); ++k) {
                            const Ref p = peds[k];
                            if (!valid(p) || !can_use_skin(p)) continue;
                            const Vec3 np = A::GET_ENTITY_COORDS(p, true);
                            if (!finite(np)) continue;
                            const float d2 = dist_sq(cposRef, np);
                            if (d2 <= skinRadius * skinRadius) candidates.push_back({d2, p});
                        }
                        std::sort(candidates.begin(), candidates.end(),
                                  [](const auto& a, const auto& b) { return a.first < b.first; });
                    }
                    if (!candidates.empty()) {
                        if (prevNpc) --appearanceRequest->candidateIndex;
                        if (nextNpc) ++appearanceRequest->candidateIndex;
                        const int count = static_cast<int>(candidates.size());
                        appearanceRequest->candidateIndex = ((appearanceRequest->candidateIndex % count) + count) % count;
                        appearanceRequest->highlightedNpc = candidates[static_cast<std::size_t>(appearanceRequest->candidateIndex)].second;
                        char distText[16];
                        const float distM = std::sqrt(candidates[static_cast<std::size_t>(appearanceRequest->candidateIndex)].first);
                        std::snprintf(distText, sizeof(distText), "%.1f", distM);
                        appearanceMessage = trf("borrow.candidate", "NPC {0}/{1} ({2} m away) - highlighted in gold",
                                                {std::to_string(appearanceRequest->candidateIndex + 1), std::to_string(count), distText});
                    } else if (!appearanceRequest->aimed) {
                        appearanceRequest->highlightedNpc = {};
                        appearanceMessage = tr("borrow.none_near", "No eligible NPC within 25 m of this clone");
                    } else if (hasAimedEntity) {
                        Ref aimed{};
                        if (A::GET_ENTITY_PLAYER_IS_FREE_AIMING_AT(A::GET_PLAYER_INDEX(), shvi_p2u(&aimed)) &&
                            valid(aimed) && A::IS_ENTITY_A_PED(aimed) && can_use_skin(aimed)) {
                            appearanceRequest->highlightedNpc = aimed;
                            appearanceMessage = tr("borrow.locked", "Target NPC locked - press Enter or A to confirm");
                        } else {
                            appearanceRequest->highlightedNpc = {};
                            appearanceMessage = tr("borrow.aim_eligible", "Aim the protagonist at an eligible NPC within 25 m");
                        }
                    }
                    if (confirm && coop_input::GameHasFocus()) {
                        confirmedAppearance = appearanceRequest;
                    }
                }
            }
        }
        std::atomic<bool>* stealReqs[] = {&g_reqStealSkin1, &g_reqStealSkin2, &g_reqStealSkin3};
        for (std::size_t idx = 0; idx < std::size(stealReqs); ++idx) {
            const bool legacyRequest = stealReqs[idx]->exchange(false);
            const bool fromMenu = confirmedAppearance && confirmedAppearance->slot == idx;
            if (!fromMenu && (!legacyRequest || menuAvailable)) continue;
            // English in the status file (diagnostics), translated in the on-screen prompt
            const auto appearance_feedback = [&](const char* key, const char* text) {
                if (fromMenu) appearanceMessage = tr(key, text);
                set_status(text);
            };
            const auto selected = find_active_clone(clones, idx);
            if (selected == clones.end()) {
                appearance_feedback("borrow.needs_clone", "Create that clone before changing its appearance");
                if (fromMenu && confirmedAppearance->immediate) appearanceRequest.reset();
                continue;
            }
            auto& clone = *selected;
            if (hasInVeh && A::IS_PED_IN_ANY_VEHICLE(clone.actor, false, false, true)) {
                appearance_feedback("borrow.in_vehicle", "The receiving clone must leave its vehicle");
                if (fromMenu && confirmedAppearance->immediate) appearanceRequest.reset();
                continue;
            }
            const Vec3 position = A::GET_ENTITY_COORDS(clone.actor, true);
            if (!finite(position)) continue;

            Ref npc{};
            Ref aimed{};
            constexpr float skinRadius = 25.0f;
            if (fromMenu && !confirmedAppearance->immediate && valid(confirmedAppearance->highlightedNpc) &&
                can_use_skin(confirmedAppearance->highlightedNpc)) {
                npc = confirmedAppearance->highlightedNpc;
            } else if ((!fromMenu || confirmedAppearance->aimed) && hasAimedEntity &&
                A::GET_ENTITY_PLAYER_IS_FREE_AIMING_AT(A::GET_PLAYER_INDEX(), shvi_p2u(&aimed)) && valid(aimed)) {
                const Vec3 playerPos = A::GET_ENTITY_COORDS(player, true);
                if (!A::IS_ENTITY_A_PED(aimed) || !can_use_skin(aimed) ||
                    !(dist_sq(playerPos, A::GET_ENTITY_COORDS(aimed, true)) <= skinRadius * skinRadius)) {
                    appearance_feedback("borrow.target_unavailable", "The targeted NPC is unavailable");
                    continue;
                }
                npc = aimed;
            } else if (!fromMenu || !confirmedAppearance->aimed) {
                npc = find_nearest_skin_source(position, skinRadius, can_use_skin);
            }
            if (!valid(npc)) {
                if (fromMenu && confirmedAppearance->aimed) {
                    appearance_feedback("borrow.aim_eligible", "Aim the protagonist at an eligible NPC within 25 m");
                } else {
                    appearance_feedback("borrow.none_near_short", "No eligible NPC near this clone");
                }
                if (fromMenu && confirmedAppearance->immediate) appearanceRequest.reset();
                continue;
            }

            if (slot_cleaning(clone.slotId) || !can_release_actor(clone) ||
                find_pending_clone(clone.slotId) != pendingSpawns.end()) continue;
            // Reuse this exact entity: the model key alone cannot retain the NPC's outfit.
            CloneSlot replacement{};
            replacement.actor = npc;
            replacement.slotId = clone.slotId;
            replacement.usesNpcAppearance = true;
            replacement.npcRelationship = hasGetRelGroup ? A::GET_PED_RELATIONSHIP_GROUP_HASH(npc) : 0;
            replacement.npcDefaultRelationship = hasGetRelDefault ?
                A::GET_PED_RELATIONSHIP_GROUP_DEFAULT_HASH(npc) : replacement.npcRelationship;
            replacement.npcBlockedEvents = hasGetBlockAI && A::_GET_BLOCKING_OF_NON_TEMPORARY_EVENTS(npc);
            replacement.device = clone.device;
            replacement.extraWeapons = clone.extraWeapons;
            replacement.lastEquippedWeapon = clone.lastEquippedWeapon;
            replacement.weaponIdx = clone.weaponIdx;
            // 4PlayersCoop v2.0.0 (vyksav), adapted for TwinPort on 2026-12-18.
            // Retain the task through the coordinate native, then replace it with our own work.
            if (hasCoordsNoOffset) A::SET_ENTITY_COORDS_NO_OFFSET(npc, position, true, false, false, -1.0f);
            else A::SET_ENTITY_COORDS(npc, position, true, false, false, false, -1.0f);
            if (!dispatched()) {
                set_status("Could not move the selected NPC");
                continue;
            }
            lock_clone_ai(npc, player, true);
            clear_npc_behavior(npc);
            if (hasStand) A::TASK_STAND_STILL(npc, -1);
            arm_clone(replacement, hasGiveWpnCol);
            release_actor(clone, false);
            clone = replacement;
            char msg[160];
            std::snprintf(msg, sizeof(msg), "story_probe: clone %zu took exact NPC %llX:%llX (%s)",
                          idx + 1, static_cast<unsigned long long>(npc.lo), static_cast<unsigned long long>(npc.hi),
                          same(npc, aimed) ? "aimed" : "selected");
            api->log(msg);
            if (fromMenu) appearanceRequest.reset();
            update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
        }
        if (appearanceRequest && !appearanceRequest->immediate) {
            const std::string instruction = appearanceRequest->aimed ?
                tr("borrow.aim", "Aim the protagonist at an NPC within 25 m") : tr("borrow.select", "Select an eligible NPC within 25 m of this clone");
            shvi::ui::DrawList prompt = coop_menu::Menu::AppearancePrompt(
                appearanceRequest->slot, appearanceMessage.empty() ? instruction : appearanceMessage);
            if (hasScreenCoord && valid(appearanceRequest->highlightedNpc) &&
                A::DOES_ENTITY_EXIST(appearanceRequest->highlightedNpc)) {
                const Vec3 np = A::GET_ENTITY_COORDS(appearanceRequest->highlightedNpc, true);
                float sx = 0.0f, sy = 0.0f;
                if (finite(np) &&
                    A::GET_SCREEN_COORD_FROM_WORLD_COORD(Vec3{np.x, np.y, np.z + 0.55f},
                                                         shvi_p2u(&sx), shvi_p2u(&sy)) &&
                    sx >= 0.02f && sx <= 0.98f && sy >= 0.02f && sy <= 0.98f) {
                    coop_menu::Menu::AppendReticle(prompt, sx, sy, {255, 220, 60, 255}, "NPC");
                }
            }
            shvi::ui::Submit(menuRenderer, prompt);
        }

        if (dropInCamera && !clones.empty()) {
            dropInCamera = false;
            if (coopCam.supported && !dynamicCameraSelected && rules.dynamicCamera) {
                dynamicCameraSelected = true;
                nextCameraAttemptMs = 0;
                api->log("story_probe: dynamic camera on for the player who joined");
            }
        }
        if (g_reqToggleCam.exchange(false)) {
            api->log("story_probe: [Ctrl+6] camera toggle requested");
            if (dynamicCameraSelected) {
                dynamicCameraSelected = false;
                coopCam.hasPose = false;
                if (coopCam.active) coopCam.disable();
                update_hud_ready(clones, false, winmmPads);
                rules.dynamicCamera = false;
                save_rules();
            } else if (!coopCam.supported) {
                api->log("story_probe: [Ctrl+6] gameplay viewport hook unavailable");
                set_status("Dynamic camera unavailable for this game build");
            } else if (clones.empty()) {
                api->log("story_probe: [Ctrl+6] no clone is ready");
                set_status("Create a clone before enabling dynamic camera");
            } else {
                dynamicCameraSelected = true;
                nextCameraAttemptMs = 0;
                rules.dynamicCamera = true;
                save_rules();
            }
        }

        if (g_reqDelete.exchange(false)) {
            if (clones.empty()) {
                set_status("No active clone to remove");
            } else {
                const auto last = std::max_element(clones.begin(), clones.end(),
                    [](const CloneSlot& lhs, const CloneSlot& rhs) { return lhs.slotId < rhs.slotId; });
                request_remove(last->slotId);
            }
        }

        if (g_reqSpawn.exchange(false)) {
            bool queued = false;
            for (std::size_t slot = 0; slot < kMaxClones; ++slot) {
                if (request_create(slot)) {
                    queued = true;
                    set_status("Creating clone...");
                    break;
                }
            }
            if (!queued) set_status("All three clone slots are occupied");
        }

        for (auto it = pendingSpawns.begin(); it != pendingSpawns.end();) {
            if (!it->sample) {
                ++it;
                continue;
            }
            it->sample->Tick();
            const Ref confirmed = it->sample->ConfirmedSpawn();
            if (valid(confirmed)) {
                if (!is_owned_clone(confirmed, player) || is_already_tracked(confirmed)) {
                    api->log("story_probe: clone identity check failed");
                    spawnFailed[it->slotId] = true;
                } else if (valid(it->recipient)) {
                    const auto target = find_active_clone(clones, it->slotId);
                    CloneSlot replacement{};
                    replacement.actor = confirmed;
                    replacement.slotId = it->slotId;
                    if (target == clones.end() || !same(target->actor, it->recipient) ||
                        slot_cleaning(it->slotId) || !can_release_actor(*target) ||
                        trainer::ModelOf(confirmed) != it->model ||
                        A::IS_PED_IN_ANY_VEHICLE(target->actor, false, false, true)) {
                        release_actor(replacement, false);
                        set_status("Could not change character");
                    } else {
                        replacement.independentModel = it->model;
                        replacement.characterName = protagonist_model_name(it->model);
                        replacement.device = target->device;
                        replacement.extraWeapons = target->extraWeapons;
                        replacement.lastEquippedWeapon = target->lastEquippedWeapon;
                        replacement.weaponIdx = target->weaponIdx;
                        lock_clone_ai(confirmed, player);
                        if (hasStand) A::TASK_STAND_STILL(confirmed, -1);
                        arm_clone(replacement, hasGiveWpnCol);
                        release_actor(*target, false);
                        *target = std::move(replacement);
                        wantReal = it->slotId;
                        update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
                        set_status("Character changed");
                    }
                } else {
                    CloneSlot slot{};
                    slot.actor = confirmed;
                    slot.slotId = it->slotId;
                    slot.characterName = protagonist_model_name(trainer::ModelOf(confirmed));
                    if (it->model && trainer::ModelOf(confirmed) == it->model) slot.independentModel = it->model;
                    if (slot.independentModel && joinedAs[slot.slotId]) {
                        wantReal = slot.slotId;
                        realRefusals = personaTries = 0;
                        personaNext = personaCalled = false;
                    }
                    joinedAs[slot.slotId] = false;
                    const auto& preferences = slotPreferences[slot.slotId];
                    if (!legacyDemo) {
                        if (preferences.autoAssignDevice) {
                            slot.device = pick_default_device(clones, padConnected, winmmPads, primaryPad, slotPreferences);
                        } else if (preferences.device != primaryPad && !device_in_use(clones, preferences.device)) {
                            slot.device = preferences.device;
                        }
                    }
                    lock_clone_ai(confirmed, player);
                    if (hasClearTask) A::CLEAR_PED_TASKS(confirmed, true, true);
                    if (hasStand) A::TASK_STAND_STILL(confirmed, -1);
                    arm_clone(slot, hasGiveWpnCol);
                    clones.push_back(slot);
                    char logBuf[224];
                    std::snprintf(logBuf, sizeof(logBuf), "story_probe: clone %zu READY (device=%s)",
                                  slot.slotId + 1, device_name(legacyDemo
                                      ? demo_device(slot.slotId, g_demoTarget, primaryPad, clones) : slot.device, winmmPads));
                    api->log(logBuf);
                    // Joining inside a shop or a home: which interior and room each one is in.
                    static const bool hasInterior = has("GET_INTERIOR_FROM_ENTITY") && has("GET_ROOM_KEY_FROM_ENTITY");
                    if (hasInterior) {
                        const Vec3 p1 = A::GET_ENTITY_COORDS(player, true), p2 = A::GET_ENTITY_COORDS(confirmed, true);
                        std::snprintf(logBuf, sizeof(logBuf),
                                      "story_probe: clone %zu interior %d room %08x at %.1f,%.1f,%.1f, player interior %d room %08x at %.1f,%.1f,%.1f",
                                      slot.slotId + 1, A::GET_INTERIOR_FROM_ENTITY(confirmed), A::GET_ROOM_KEY_FROM_ENTITY(confirmed),
                                      p2.x, p2.y, p2.z, A::GET_INTERIOR_FROM_ENTITY(player), A::GET_ROOM_KEY_FROM_ENTITY(player),
                                      p1.x, p1.y, p1.z);
                        api->log(logBuf);
                    }
                    update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
                }
                it = pendingSpawns.erase(it);
            } else if (!it->sample->SpawnPending() && !it->sample->SpawnUncertain()) {
                api->log("story_probe: clone creation ended without an actor");
                spawnFailed[it->slotId] = true;
                it = pendingSpawns.erase(it);
                set_status("Could not create the clone. Try again.");
            } else {
                if (!it->reportedDelayed && (it->sample->SpawnUncertain() || tNow - it->startMs >= 6000)) {
                    it->reportedDelayed = true;
                    api->log("story_probe: spawn unresolved, keeping the request in its slot");
                }
                ++it;
            }
        }
        // Once delayed, the request keeps its own pin and slot. The next
        // request can proceed because it accepts only its own task result.
        const auto queued = std::find_if(pendingSpawns.begin(), pendingSpawns.end(),
            [](const PendingSpawn& spawn) { return !spawn.sample; });
        if (queued != pendingSpawns.end() && std::none_of(pendingSpawns.begin(), pendingSpawns.end(),
                [](const PendingSpawn& spawn) { return spawn.sample && !spawn.reportedDelayed; })) {
            auto& retry = *queued;
            std::optional<Vec3> position;
            bool validRecipient = true;
            if (valid(retry.recipient)) {
                const auto target = find_active_clone(clones, retry.slotId);
                validRecipient = target != clones.end() && same(target->actor, retry.recipient) &&
                    !A::IS_PED_IN_ANY_VEHICLE(target->actor, false, false, true);
                if (validRecipient) {
                    const Vec3 origin = A::GET_ENTITY_COORDS(retry.recipient, true);
                    validRecipient = finite(origin);
                    if (validRecipient) position = Vec3{origin.x + 1.2f, origin.y, origin.z};
                }
            }
            if (!validRecipient) {
                pendingSpawns.erase(queued);
                set_status("Character change cancelled");
            } else if (canWaitForPedOwner && !shvi::invoke<std::int32_t>(requestPedOwner)) {
                if (!retry.waitingSinceMs) {
                    retry.waitingSinceMs = tNow;
                    api->log("story_probe: waiting for a game script that can create the requested clone");
                } else if (tNow - retry.waitingSinceMs >= 30000) {
                    api->log("story_probe: no eligible game script for clone creation (30s)");
                    spawnFailed[retry.slotId] = true;
                    pendingSpawns.erase(queued);
                    set_status("The game could not create this clone here. Try again.");
                }
            } else if (start_spawn(retry.sample, player, retry.slotId, hasForward, "queued spawn requested", retry.model, position)) {
                retry.startMs = tNow;
            } else {
                spawnFailed[retry.slotId] = true;
                pendingSpawns.erase(queued);
                set_status("Could not retry clone creation");
            }
        }

        // Auto-reunite clones when the protagonist respawns after death/arrest, screen fade, or a sudden teleport
        const Vec3 livePlayerPos = valid(player) ? A::GET_ENTITY_COORDS(player, true) : Vec3{};
        const bool screenFadedIn = !hasScreenFade || A::IS_SCREEN_FADED_IN();
        const bool protDeadOrBusted = valid(player) &&
            ((hasIsDead && A::IS_ENTITY_DEAD(player)) ||
             (hasPedDead && A::IS_PED_DEAD_OR_DYING(player, true)) ||
             (hasBeingArrested && A::IS_PED_BEING_ARRESTED(player) != 0));
        bool autoRespawnBring = false;
        if (protDeadOrBusted || !screenFadedIn) {
            if (driverRumbleEnabled) inputBridge.SetDriverRumble(-1);
            if (!clones.empty()) pendingRespawnReunite = true;
        } else if (valid(player) && finite(livePlayerPos)) {
            const bool suddenWarp = hasLastPlayerPos && dist_sq(livePlayerPos, lastKnownPlayerPos) > (35.0f * 35.0f);
            if ((pendingRespawnReunite || suddenWarp) && !clones.empty()) {
                autoRespawnBring = true;
                pendingRespawnReunite = false;
                // Snap dynamic camera cleanly to the new spawn location instead of panning across the map
                coopCam.hasPose = false;
                if (coopCam.active) coopCam.disable();
                nextCameraAttemptMs = 0;
            }
            lastKnownPlayerPos = livePlayerPos;
            hasLastPlayerPos = true;
        }

        const bool manualBring = g_reqBring.exchange(false);
        if (manualBring || autoRespawnBring) {
            if (clones.empty()) {
                if (manualBring) {
                    set_status(!pendingSpawns.empty() ? "Wait for clone creation to finish" : "Create a clone before reuniting the team");
                }
            } else {
                for (int i = 0; i < static_cast<int>(clones.size()); ++i) {
                    auto& c = clones[i];
                    if (c.borrowed && !manualBring && !c.isDowned) {
                        c.regroupAtMs = tNow + 4000;  // a mission puts them where it wants: only if it did not
                        continue;
                    }
                    if (c.isDowned) {
                        // The team respawns together: a downed player stands up again beside player 1.
                        if (autoRespawnBring) revive_clone(c, player, false);
                        continue;
                    }
                    Vec3 target = spot_near_player(player, hasForward, static_cast<int>(c.slotId));
                    if (finite(target)) {
                        if (hasClearTask) A::CLEAR_PED_TASKS(c.actor, true, true);
                        A::SET_ENTITY_COORDS(c.actor, target, false, false, false, false, -1.0f);
                        c.guardFreeUntilMs = tNow + 2000;
                        lock_clone_ai(c.actor, player, c.usesNpcAppearance);
                        if (hasStand) A::TASK_STAND_STILL(c.actor, -1);
                        c.wasMoving = false;
                        c.wasInVeh = false;
                        c.wasAiming = false;
                        c.lastAimLock = {};
                        c.lastTaskHdgRad = -10.0f;
                        clear_clone_veh_target(c);
                    }
                }
                if (autoRespawnBring) {
                    api->log("story_probe: auto-reunited clones after protagonist respawn/teleport");
                    set_status("Team reunited at protagonist respawn");
                }
                update_hud_ready(clones, coopCam.renderConfirmed, winmmPads);
            }
        }

        if (menuAvailable && joinPick) {
            shvi::ui::Submit(menuRenderer, coop_menu::Menu::JoinPrompt(joinPick->player,
                {protagonist_model_name(join_models(player)[0]), protagonist_model_name(join_models(player)[1])},
                static_cast<std::size_t>(joinPick->choice)));
        }
        if (menuAvailable && !secondView.bench.hud.empty()) shvi::ui::Submit(menuRenderer, secondView.bench.hud);
        if (clones.empty()) {
            storyScene = false;
            sceneSinceMs = 0;
            release_protected_drivers();
            passengerEntry.redirect(false);
            passengerEntry.take_request();
            if (coopCam.active) coopCam.disable();
            if (!secondView.bench_step(tNow, hasSetCtrlVal, hasIdleCamera, pad_touched(padStates, padConnected)))
                secondView.stop();
            coopCamPausedForVeh = false;
            nextCameraAttemptMs = 0;
            continue;
        }

        Vec3 ppos = A::GET_ENTITY_COORDS(player, true);
        std::vector<Vec3> groupPositions;
        std::vector<Vec3> clonePositions(clones.size());
        std::vector<bool> cloneInVehList(clones.size(), false);
        if (finite(ppos)) groupPositions.push_back(ppos);
        for (std::size_t i = 0; i < clones.size(); ++i) {
            clonePositions[i] = A::GET_ENTITY_COORDS(clones[i].actor, true);
            if (!clones[i].isDowned && finite(clonePositions[i])) groupPositions.push_back(clonePositions[i]);
            cloneInVehList[i] = hasInVeh ? A::IS_PED_IN_ANY_VEHICLE(clones[i].actor, false, false, false) : false;
        }

        const bool playerInVeh = hasInVeh && A::IS_PED_IN_ANY_VEHICLE(player, false, false, false);
        const Ref playerVehicle = playerInVeh && hasGetVehUsing ? A::GET_VEHICLE_PED_IS_USING(player, false) : Ref{};
        auto playerApproach = get_vehicle_approach(player, hasEntering && !playerInVeh);
        if (valid(exclusiveVehicle)) {
            const bool riding = playerInVeh && same(playerVehicle, exclusiveVehicle);
            const auto driver = std::find_if(clones.begin(), clones.end(), [&](const CloneSlot& clone) {
                return same(clone.actor, exclusiveDriver) && !clone.isDowned;
            });
            if (riding) exclusiveUntilMs = tNow;
            if (driver == clones.end() || (!riding && tNow >= exclusiveUntilMs)) release_exclusive_driver();
        }
        const bool protectDriver = canBoardAsPassenger && hasGetVehUsing && finite(ppos);
        Ref nearbyCloneCar{};
        Ref interruptedCloneCar{};
        float closestCloneCar = kPassengerEntryRadius * kPassengerEntryRadius;
        if (protectDriver) {
            for (std::size_t i = 0; i < clones.size(); ++i) {
                const auto& clone = clones[i];
                if (!cloneInVehList[i] || tNow < clone.leavePendingUntilMs) continue;
                const Ref vehicle = A::GET_VEHICLE_PED_IS_USING(clone.actor, false);
                if (!valid(vehicle) || !A::DOES_ENTITY_EXIST(vehicle) ||
                    !same(A::GET_PED_IN_VEHICLE_SEAT(vehicle, kDriverSeat), clone.actor)) continue;
                const Vec3 position = A::GET_ENTITY_COORDS(vehicle, true);
                if (!finite(position)) continue;
                const float distance = dist_sq(ppos, position);
                if (distance < closestCloneCar) {
                    nearbyCloneCar = vehicle;
                    closestCloneCar = distance;
                }
                if ((hasGetJacker && same(A::GET_PEDS_JACKER(clone.actor), player)) ||
                    (hasBeingJacked && A::IS_PED_BEING_JACKED(clone.actor))) {
                    interruptedCloneCar = vehicle;
                }
                constexpr float guardRadius = kPassengerEntryRadius + 4.0f;
                if (playerInVeh || distance > guardRadius * guardRadius) continue;
                auto guard = std::find_if(protectedDrivers.begin(), protectedDrivers.end(),
                    [&](const ProtectedDriver& old) { return same(old.vehicle, vehicle); });
                if (guard == protectedDrivers.end()) {
                    protectedDrivers.push_back({vehicle, clone.actor,
                        canLockDoors ? A::GET_VEHICLE_DOOR_LOCK_STATUS(vehicle) : 0,
                        canLockForPlayer && A::GET_VEHICLE_DOORS_LOCKED_FOR_PLAYER(vehicle, player), tNow});
                    guard = std::prev(protectedDrivers.end());
                }
                guard->driver = clone.actor;
                guard->lastAtWheelMs = tNow;
                if (canLockDoors && A::GET_VEHICLE_DOOR_LOCK_STATUS(vehicle) < 2) {
                    A::SET_VEHICLE_DOORS_LOCKED(vehicle, 2);
                }
                if (canLockForPlayer && !A::GET_VEHICLE_DOORS_LOCKED_FOR_PLAYER(vehicle, player)) {
                    A::SET_VEHICLE_DOORS_LOCKED_FOR_ALL_PLAYERS(vehicle, true);
                }
            }
        }

        for (auto guard = protectedDrivers.begin(); guard != protectedDrivers.end();) {
            const auto driver = std::find_if(clones.begin(), clones.end(), [&](const CloneSlot& clone) {
                return same(clone.actor, guard->driver);
            });
            const bool guardRecent = protectDriver && driver != clones.end() &&
                tNow >= driver->leavePendingUntilMs && tNow - guard->lastAtWheelMs < 1200 &&
                A::DOES_ENTITY_EXIST(guard->vehicle);
            if (guardRecent && !playerInVeh && hasGetJacker &&
                same(A::GET_PEDS_JACKER(driver->actor), player)) {
                interruptedCloneCar = guard->vehicle;
            }
            if (guardRecent && !guard->returnDriverUntilMs && same(guard->vehicle, playerVehicle) &&
                same(A::GET_PED_IN_VEHICLE_SEAT(guard->vehicle, kDriverSeat), player)) {
                const auto seat = free_passenger_seat(guard->vehicle, hasSeatFree, {}, clones, player, tNow);
                if (seat) {
                    A::SET_PED_INTO_VEHICLE(player, guard->vehicle, *seat);
                    guard->returnDriverUntilMs = tNow + 3000;
                } else if (hasLeaveVeh) {
                    restore_vehicle_lock(*guard);
                    A::TASK_LEAVE_VEHICLE(player, guard->vehicle, 0, Ref{}, 0, 0);
                    guard->returnDriverUntilMs = tNow + 3000;
                    set_status("No free passenger seats");
                }
            }
            if (protectDriver && driver != clones.end() && tNow < guard->returnDriverUntilMs &&
                A::DOES_ENTITY_EXIST(guard->vehicle)) {
                if (!seat_free(guard->vehicle, kDriverSeat, hasSeatFree)) {
                    ++guard;
                    continue;
                }
                cancel_vehicle_entry(driver->actor);
                A::SET_PED_INTO_VEHICLE(driver->actor, guard->vehicle, kDriverSeat);
                api->log("story_probe: restored clone driver after interrupted entry");
            }
            if (protectDriver && guard->lastAtWheelMs == tNow) {
                ++guard;
            } else if (guardRecent && !playerInVeh &&
                       (same(guard->vehicle, playerApproach.vehicle) || same(guard->vehicle, interruptedCloneCar) ||
                        dist_sq(ppos, A::GET_ENTITY_COORDS(guard->vehicle, true)) <
                            kPassengerEntryRadius * kPassengerEntryRadius)) {
                ++guard;
            } else {
                restore_vehicle_lock(*guard);
                guard = protectedDrivers.erase(guard);
            }
        }

        const bool enterRequested = passengerEntry.take_request();
        const bool primaryEnterDown = vehicle_button_down(primaryPad, padStates, winmmPads);
        const bool primaryPressed = primaryEnterDown && !primaryEnterWasDown;
        const bool requestFromPrimary = enterRequested &&
            (primaryPad == InputDevice::None || primaryPad == InputDevice::Keyboard ||
             primaryEnterDown || primaryEnterWasDown);
        primaryEnterWasDown = primaryEnterDown;
        if (canBoardAsPassenger && !playerInVeh && finite(ppos) &&
            (!hasGameplayView || coopCam.renderConfirmed || A::IS_GAMEPLAY_CAM_RENDERING())) {
            const Ref nearest = valid(nearbyCloneCar) ? nearbyCloneCar :
                passengerEntry.nearby_vehicle(ppos, tNow, requestFromPrimary);
            const bool occupiedNearby = valid(nearest) && A::DOES_ENTITY_EXIST(nearest) &&
                (seat_occupied(nearest, kDriverSeat) ||
                 seat_reserved(nearest, kDriverSeat, {}, clones, player, tNow));
            passengerEntry.redirect(occupiedNearby);

            Ref target = interruptedCloneCar;
            if (valid(playerApproach.vehicle) &&
                (seat_occupied(playerApproach.vehicle, playerApproach.seat, player) ||
                 seat_reserved(playerApproach.vehicle, playerApproach.seat, {}, clones, player, tNow))) {
                target = playerApproach.vehicle;
            }
            if (hasIsJacking && A::IS_PED_JACKING(player)) {
                const Ref victim = hasGetJackTarget ? A::GET_JACK_TARGET(player) : Ref{};
                const Ref victimCar = valid(victim) && hasGetVehUsing
                    ? A::GET_VEHICLE_PED_IS_USING(victim, false) : Ref{};
                if (valid(victimCar)) target = victimCar;
                else if (!valid(target)) target = valid(playerApproach.vehicle) ? playerApproach.vehicle : nearest;
            }
            if (!valid(target) && occupiedNearby &&
                (requestFromPrimary || (primaryPressed && valid(nearbyCloneCar)))) target = nearest;

            if (valid(target) && A::DOES_ENTITY_EXIST(target)) {
                cancel_vehicle_entry(player);
                playerApproach = {};
                const auto seat = free_passenger_seat(target, hasSeatFree, {}, clones, player, tNow);
                if (seat) {
                    if (useExclusiveDriver) {
                        const Ref wheel = A::GET_PED_IN_VEHICLE_SEAT(target, kDriverSeat);
                        const bool wheelKnown = dispatched();
                        const auto cloneDriver = std::find_if(clones.begin(), clones.end(), [&](const CloneSlot& clone) {
                            return same(clone.actor, wheel) && !clone.isDowned &&
                                tNow >= clone.leavePendingUntilMs;
                        });
                        if (wheelKnown && cloneDriver != clones.end() &&
                            (same(exclusiveVehicle, target) || release_exclusive_driver())) {
                            A::SET_VEHICLE_EXCLUSIVE_DRIVER(target, wheel, 0);
                            if (dispatched()) {
                                exclusiveVehicle = target;
                                exclusiveDriver = wheel;
                                exclusiveUntilMs = tNow + 2500;
                                api->log("story_probe: passenger exclusive driver requested");
                            }
                        }
                    }
                    A::SET_PED_INTO_VEHICLE(player, target, *seat);
                    api->log("story_probe: protagonist assigned a free passenger seat");
                } else {
                    set_status("No free passenger seats");
                }
                if (same(target, interruptedCloneCar) && seat_free(target, kDriverSeat, hasSeatFree)) {
                    const auto guard = std::find_if(protectedDrivers.begin(), protectedDrivers.end(),
                        [&](const ProtectedDriver& old) { return same(old.vehicle, target); });
                    if (guard != protectedDrivers.end() && is_already_tracked(guard->driver) &&
                        A::DOES_ENTITY_EXIST(guard->driver)) {
                        cancel_vehicle_entry(guard->driver);
                        A::SET_PED_INTO_VEHICLE(guard->driver, target, kDriverSeat);
                    }
                }
            }
        } else {
            passengerEntry.redirect(false);
        }
        bool allInSameVeh = playerInVeh && !clones.empty();
        if (allInSameVeh) {
            Ref pVeh = hasGetVehUsing ? A::GET_VEHICLE_PED_IS_USING(player, false) : Ref{};
            for (std::size_t i = 0; i < clones.size(); ++i) {
                if (!cloneInVehList[i]) {
                    allInSameVeh = false;
                    break;
                }
                bool sameVeh = false;
                if (hasGetVehUsing && valid(pVeh)) {
                    Ref cVeh = A::GET_VEHICLE_PED_IS_USING(clones[i].actor, false);
                    sameVeh = valid(cVeh) && same(pVeh, cVeh);
                }
                if (!hasGetVehUsing && finite(ppos) && finite(clonePositions[i])) {
                    sameVeh = dist_sq(ppos, clonePositions[i]) < 16.0f;
                }
                if (!sameVeh) {
                    allInSameVeh = false;
                    break;
                }
            }
        }

        // 4PlayersCoop v2.1.0 (vyksav, 9a8fad9): mirror title motors to the verified co-op driver.
        Ref remoteRumbleDriver{};
        if (driverRumbleEnabled) {
            int driverMotorSlot = -1;
            if (hostRouting && inputStamp.coherent && !muteForMenu && !menu.IsOpen() && !appearanceRequest &&
                !legacyDemo && !g_demoTarget && coop_input::GameHasFocus() &&
                playerInVeh && valid(playerVehicle) && hasGetSeat) {
                const Ref wheel = A::GET_PED_IN_VEHICLE_SEAT(playerVehicle, kDriverSeat);
                if (dispatched() && valid(wheel) && !same(wheel, player)) {
                    const auto owner = std::find_if(clones.begin(), clones.end(), [&](const CloneSlot& clone) {
                        return same(clone.actor, wheel) && !clone.isDowned && tNow >= clone.leavePendingUntilMs;
                    });
                    if (owner != clones.end() && owner->device != primaryPad) {
                        const auto slot = std::find(kControllerSlots.begin(), kControllerSlots.end(), owner->device);
                        if (slot != kControllerSlots.end()) {
                            const int index = static_cast<int>(slot - kControllerSlots.begin());
                            if (index == remoteSlot) remoteRumbleDriver = wheel;
                            else if (padConnected[index] && (hostInput.connected & (1u << index)))
                                driverMotorSlot = index;
                        }
                    }
                }
            }
            inputBridge.SetDriverRumble(driverMotorSlot,
                driverMotorSlot >= 0 ? hostInput.motorGeneration[driverMotorSlot] : 0);
        }

        const bool pauseForVehicle = dynamicCameraSelected && allInSameVeh;
        if (pauseForVehicle != coopCamPausedForVeh) {
            coopCamPausedForVeh = pauseForVehicle;
            if (pauseForVehicle) {
                set_status("Shared vehicle | Dynamic camera resumes when the team separates");
            } else {
                nextCameraAttemptMs = 0;
            }
        }

        const bool gameplayView = hasGameplayView && A::IS_GAMEPLAY_CAM_RENDERING();
        const bool cinematicView = (hasCinematicView && A::IS_CINEMATIC_CAM_RENDERING()) ||
            (hasIdleCamera && A::IS_CINEMATIC_IDLE_CAM_RENDERING());
        // With the second view each player keeps a camera of their own: no shared camera.
        // Player 1 aims with the game's own aim. The game aims from its own camera, so while it is up the screen
        // shows that camera: stance, crosshair and bullets agree, as in solo. The shared camera comes back after.
        // The aim button with a gun in hand also counts: the aim camera alone flickers while the gun comes up,
        // and each flicker would swap the views. A short hold after release smooths quick taps.
        const bool p1AimEngaged = valid(player) && !menuBlocksGameplay &&
            ((hasAimCamActive && A::IS_AIM_CAM_ACTIVE()) ||
             (hasPlayerFreeAim && A::IS_PLAYER_FREE_AIMING(A::GET_PLAYER_INDEX())) ||
             (hasControlPressed && A::IS_CONTROL_PRESSED(0, 0xF84FA74Fu /* INPUT_AIM */) &&
              is_firearm_weapon(clone_current_weapon(player, hasGetCurWpn, hasHeldWpn))));
        if (p1AimEngaged) p1AimHoldUntilMs = tNow + 350;
        const bool p1NativeAim = valid(player) && tNow < p1AimHoldUntilMs;
        if (p1NativeAim) nextCameraAttemptMs = 0;
        const bool sceneNow = !screenFadedIn ||
            (sceneByCamera && hasGameplayView && !gameplayView && !cinematicView && !p1AimEngaged && !protDeadOrBusted && !p1Down.down);
        if (!sceneNow) sceneSinceMs = 0;
        else if (!sceneSinceMs) sceneSinceMs = tNow;
        const bool sceneWas = storyScene;
        storyScene = sceneNow && tNow - sceneSinceMs >= 250;
        if (storyScene != sceneWas) {
            // On and off again and again: the split itself is taken for a scene. Then only black screens count.
            if (tNow - sceneCountMs > 6000) sceneCountMs = tNow, sceneChanges = 0;
            if (++sceneChanges > 6 && sceneByCamera) {
                sceneByCamera = false;
                api->log("story_probe: scene cameras cannot be told from the split here, left out");
            }
            api->log(storyScene ? "story_probe: story scene, one picture and the game's actors" : "story_probe: story scene over, split again");
            for (auto& c : clones) {
                // A copy would stand beside the real one in the scene.
                if (!c.borrowed && hasSetVisible) A::SET_ENTITY_VISIBLE(c.actor, !storyScene);
                if (c.borrowed) {
                    if (hasBlockAI) A::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(c.actor, !storyScene);
                    if (hasKeepTask) A::SET_PED_KEEP_TASK(c.actor, !storyScene);
                    if (hasAmbientAnims) A::SET_PED_CAN_PLAY_AMBIENT_ANIMS(c.actor, storyScene);
                }
                c.wasMoving = c.wasAiming = false;
                c.lastTaskHdgRad = -10.0f;
                c.lastAimLock = {};
                c.shotTarget = {};
                c.weaponWheel = {};
                clear_clone_veh_target(c);
            }
        }
        {   // Player 1 and the real partner, together.
            const auto partner = std::find_if(clones.begin(), clones.end(), [](const CloneSlot& c) { return c.borrowed && !c.isDowned; });
            const Ref a = partner != clones.end() ? player : Ref{}, b = partner != clones.end() ? partner->actor : Ref{};
            constexpr std::uint32_t kPartners = 0x08B0B06Au;  // partnerfreeroam
            if (!valid(b)) togetherSinceMs = 0;
            else if (!togetherSinceMs) togetherSinceMs = tNow;
            const bool ready = !valid(b) || (tNow - togetherSinceMs >= 3000 && tryPartner.settled() && tryTalk.allowed());
            if (hasSpeechBond && ready && (!same(a, partnerA) || !same(b, partnerB))) {
                if (valid(b)) tryTalk.begin(tNow);
                for (const Ref old : {partnerA, partnerB})
                    if (valid(old) && A::DOES_ENTITY_EXIST(old)) A::_PED_REMOVE_SPEECH_RELATIONSHIP(old, kPartners);
                for (const Ref now : {a, b}) {
                    if (!valid(now)) continue;
                    A::_PED_APPLY_SPEECH_RELATIONSHIP(now, kPartners);
                    if (hasTalkLook) A::SET_PED_CAN_USE_AUTO_CONVERSATION_LOOKAT(now, true);
                }
                partnerA = a;
                partnerB = b;
                api->log(valid(b) ? "story_probe: Jason and Lucia are together" : "story_probe: Jason and Lucia are no longer together");
            }
            // The game offers its interaction to player 1 only. D-pad up (friendly) or down (not) from player 2 turns
            // them to each other and presses player 1's own buttons for it.
            const auto slot = partner != clones.end()
                ? std::find(kControllerSlots.begin(), kControllerSlots.end(), partner->device) : kControllerSlots.end();
            const std::uint16_t held = slot != kControllerSlots.end() && padConnected[slot - kControllerSlots.begin()]
                ? static_cast<std::uint16_t>(padStates[slot - kControllerSlots.begin()].Gamepad.wButtons) : 0xFFFF;
            const auto pressed = static_cast<std::uint16_t>(held & ~partnerButtons);
            partnerButtons = held;
            const Vec3 bp = valid(b) ? A::GET_ENTITY_COORDS(b, true) : Vec3{NAN, NAN, NAN};
            const bool near = finite(bp) && finite(ppos) && dist_sq(bp, ppos) < 5.0f * 5.0f;
            if ((pressed & (kXInputDpadUp | kXInputDpadDown)) && near && !storyScene && !muteForMenu && !menu.IsOpen() &&
                !p1AimEngaged && !playerInVeh && tNow >= interactUntilMs) {
                interactNegative = (pressed & kXInputDpadDown) != 0;
                interactUntilMs = tNow + 1600;
                interactAnswerMs = tNow + 700;
                if (has("TASK_TURN_PED_TO_FACE_ENTITY")) {
                    A::TASK_TURN_PED_TO_FACE_ENTITY(b, player, 1500, 0.0f, 0.0f, 0.0f);
                    A::TASK_TURN_PED_TO_FACE_ENTITY(player, b, 700, 0.0f, 0.0f, 0.0f);
                }
                api->log("story_probe: player 2 starts an interaction");
            }
            if (tNow < interactUntilMs) {
                if (!near || storyScene || !hasSetCtrlVal) interactUntilMs = 0;
                else {
                    A::SET_CONTROL_VALUE_NEXT_FRAME(0, 0xF8982F00u /* INPUT_INTERACT_LOCKON */, 1.0f);
                    if (tNow >= interactAnswerMs && tNow < interactAnswerMs + 250)
                        A::SET_CONTROL_VALUE_NEXT_FRAME(0, joaat(interactNegative ? "INPUT_INTERACT_LOCKON_NEG" : "INPUT_INTERACT_LOCKON_POS"), 1.0f);
                }
            }
        }
        {
            // Player 1's weapon wheel: the game's control, or LB held on their controller where it is known.
            bool lbHeld = false;
            for (std::size_t k = 0; k < kControllerSlots.size(); ++k)
                lbHeld |= kControllerSlots[k] == primaryPad && padConnected[k] &&
                    (padStates[k].Gamepad.wButtons & kXInputLeftShoulder) != 0;
            if (!lbHeld) p1WheelSinceMs = 0;
            else if (!p1WheelSinceMs) p1WheelSinceMs = tNow;
            if (!menuBlocksGameplay && !p1NativeAim && ((lbHeld && tNow - p1WheelSinceMs >= 120) ||
                (hasControlPressed && A::IS_CONTROL_PRESSED(0, joaat("INPUT_SELECT_WEAPON"))))) p1WheelUntilMs = tNow + 200;
            // The game's clock stands still in its pause menu.
            const int clock = hasGameTimer ? A::GET_GAME_TIMER() : 0;
            if (clock != lastGameClock || !hasGameTimer) lastGameClock = clock, gameClockMs = tNow;
            secondView.recentre = rules.rideRecentre;
            if (secondView.setOptions) secondView.setOptions(static_cast<unsigned>(rules.mapScale), rules.steadyLight ? 1u : 0u);
            const unsigned wheel = secondView.tell_interface(p1NativeAim, tNow < p1WheelUntilMs, tNow - gameClockMs >= 300);
            const bool wheelOpen = wheel ? wheel == 2 : tNow < p1WheelUntilMs;
            // The wheel's blur is an effect of the whole scene: it would cover player 2's half as well.
            if (wheelOpen && secondView.on() && !clones.empty() && has("ANIMPOSTFX_STOP_ALL")) A::ANIMPOSTFX_STOP_ALL();
            const bool twoViews = secondView.on() && !clones.empty() && secondView.shown.ok && hasCamCoord && !storyScene;
            secondView.hear_from(twoViews ? static_cast<unsigned>(rules.audioFrom) : 0u,
                                 twoViews ? A::GET_GAMEPLAY_CAM_COORD() : Vec3{}, secondView.shown.pos);
        }
        // What player 2 does is player 1's trouble too: the game's law only looks at player 1.
        if (tNow >= nextCrimeMs && !storyScene && !clones.empty() && valid(clones[0].actor) && valid(player) &&
            has("HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY") && has("VI_RAISE_PLAYER_WANTED_LEVEL") && has("GET_PLAYER_WANTED_LEVEL")) {
            nextCrimeMs = tNow + 250;
            constexpr std::uint32_t kCop = 0xA49E591Cu;  // "cop", the group the scripts give the police
            int stars = 0;
            const char* why = "";
            for (const auto& c : clones) {
                if (!valid(c.actor) || !A::DOES_ENTITY_EXIST(c.actor)) continue;
                const Vec3 at = A::GET_ENTITY_COORDS(c.actor, true);
                if (!finite(at)) continue;
                const Ref driven = hasGetVehUsing && hasInVeh && A::IS_PED_IN_ANY_VEHICLE(c.actor, false, false, true)
                    ? A::GET_VEHICLE_PED_IS_USING(c.actor, false) : Ref{};
                const bool drives = valid(driven) && hasGetSeat && same(A::GET_PED_IN_VEHICLE_SEAT(driven, -1), c.actor);
                if (drives) crimeCar = driven, crimeCarMs = tNow;
                const Ref car = tNow - crimeCarMs < 5000 && valid(crimeCar) && A::DOES_ENTITY_EXIST(crimeCar) ? crimeCar : Ref{};
                int seen = 0;
                Ref cops[8]{};
                int copCount = 0;
                std::vector<std::pair<Ref, bool>> hurt;
                for (const Ref ped : world_peds()) {
                    if (!valid(ped) || same(ped, player) || is_teammate(ped, player, clones) || !A::DOES_ENTITY_EXIST(ped)) continue;
                    const Vec3 where = A::GET_ENTITY_COORDS(ped, true);
                    if (!finite(where) || dist_sq(where, at) > 70.0f * 70.0f) continue;
                    const bool dead = hasIsDead && A::IS_ENTITY_DEAD(ped);
                    const bool cop = hasGetRelGroup && A::GET_PED_RELATIONSHIP_GROUP_HASH(ped) == kCop;
                    if (!dead) ++seen;
                    if (cop && !dead && copCount < 8) cops[copCount++] = ped;
                    const auto known = std::find_if(crimes.begin(), crimes.end(), [&](const auto& k) { return same(k.first, ped); });
                    if (known != crimes.end() && (known->second || !dead)) continue;
                    if (!A::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(ped, c.actor, true, true) &&
                        !(valid(car) && A::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(ped, car, true, true))) continue;
                    if (known != crimes.end()) known->second = dead;
                    else {
                        if (crimes.size() >= 96) crimes.erase(crimes.begin());
                        crimes.push_back({ped, dead});
                    }
                    if (cop) stars = std::max(stars, dead ? 3 : 2), why = dead ? "a police officer killed" : "a police officer hurt";
                    else hurt.push_back({ped, dead});
                }
                // Somebody must have seen it, the one who was hurt included if they live.
                for (const auto& [ped, dead] : hurt)
                    if (stars < 1 && (seen > 0 || copCount > 0)) stars = 1, why = dead ? "somebody killed" : "somebody hurt";
                // A bump into a police car with its crew.
                if (drives && stars < 1 && has("IS_ENTITY_TOUCHING_ENTITY") && hasVehicleSpeed && A::GET_ENTITY_SPEED(driven) > 2.0f)
                    for (int k = 0; k < copCount; ++k) {
                        const Ref theirs = A::IS_PED_IN_ANY_VEHICLE(cops[k], false, false, true) ? A::GET_VEHICLE_PED_IS_USING(cops[k], false) : Ref{};
                        if (valid(theirs) && !same(theirs, driven) && A::IS_ENTITY_TOUCHING_ENTITY(driven, theirs)) stars = 1, why = "a police car hit";
                    }
            }
            const int now = A::GET_PLAYER_WANTED_LEVEL(player);
            if (stars > now) {
                A::VI_RAISE_PLAYER_WANTED_LEVEL(player, stars);
                if (has("REPORT_POLICE_SPOTTED_PLAYER")) A::REPORT_POLICE_SPOTTED_PLAYER(player, 0);
                crimeAskedMs = tNow;
                char line[140];
                std::snprintf(line, sizeof(line), "story_probe: player 2: %s, wanted level %d asked (was %d)", why, stars, now);
                api->log(line);
            } else if (crimeAskedMs && tNow - crimeAskedMs > 3000) {
                crimeAskedMs = 0;
                api->log(("story_probe: wanted level 3 s after: " + std::to_string(now)).c_str());
            }
        }
        // Still a copy after a while, in plain clothes: only the game can bring the real one, and it does when
        // player 1 calls them. Player 2 becomes them, clothes and all, once they stand near.
        if (!clones.empty() && !storyScene && !storySwap && !wantReal) {
            const auto& c = clones[0];
            const bool copy = !c.borrowed && !valid(c.persChar) && (c.independentModel == kModelLucia || c.independentModel == kModelJason) &&
                c.independentModel != trainer::ModelOf(player);
            if (!copy) copySinceMs = 0, callHintUntilMs = 0;
            else if (!copySinceMs) copySinceMs = tNow;
            else if (tNow - copySinceMs > 25000 && !callHintUntilMs) callHintUntilMs = tNow + 14000;
        }
        // The roads round player 2, for their map: read a few squares at a time and kept.
        if (!clones.empty() && valid(clones[0].actor) && secondView.on() && has("IS_POINT_ON_ROAD")) {
            tryRoads.poll(tNow);
            const Vec3 at = A::GET_ENTITY_COORDS(clones[0].actor, true);
            if (finite(at) && tryRoads.allowed()) {
                if (roads.empty()) tryRoads.begin(tNow);
                if (roads.size() > 60000) roads.clear();
                const int cx = static_cast<int>(std::floor(at.x / kRoadCell)), cy = static_cast<int>(std::floor(at.y / kRoadCell));
                constexpr int kSpan = 2 * kRoadReach + 1;
                int asked = 0;
                for (int k = 0; k < kSpan * kSpan && asked < 24; ++k) {
                    roadNext = (roadNext + 1) % (kSpan * kSpan);
                    const int x = cx + roadNext % kSpan - kRoadReach, y = cy + roadNext / kSpan - kRoadReach;
                    auto& cell = roads[{x, y}];
                    // No road, asked before the game had loaded that part: asked again later.
                    if (cell.askedMs && (cell.road || tNow - cell.askedMs < 12000)) continue;
                    cell.askedMs = tNow;
                    cell.road = A::IS_POINT_ON_ROAD(Vec3{(x + 0.5f) * kRoadCell, (y + 0.5f) * kRoadCell, at.z}, Ref{});
                    ++asked;
                }
            }
        }
        // Traffic far from player 1 moves on rails, without real collisions: cars went through player 2, and none
        // could be stopped or taken. Those near player 2 get their physics back.
        if (tNow >= nextTrafficMs && has("SET_DISABLE_SUPERDUMMY")) {
            nextTrafficMs = tNow + 500;
            std::vector<Ref> now;
            const Vec3 me = valid(player) ? A::GET_ENTITY_COORDS(player, true) : Vec3{NAN, NAN, NAN};
            const Vec3 other = !clones.empty() && valid(clones[0].actor) ? A::GET_ENTITY_COORDS(clones[0].actor, true) : Vec3{NAN, NAN, NAN};
            if (!storyScene && finite(me) && finite(other) && dist_sq(me, other) > 25.0f * 25.0f) {
                std::vector<Ref> vehs(256);
                const int n = shvi::world_get_all(SHVI_ENTITY_VEHICLE, vehs.data(), static_cast<int>(vehs.size()));
                for (int k = 0; k < n && k < static_cast<int>(vehs.size()) && now.size() < 24; ++k) {
                    if (!valid(vehs[k]) || !A::DOES_ENTITY_EXIST(vehs[k])) continue;
                    const Vec3 at = A::GET_ENTITY_COORDS(vehs[k], true);
                    if (finite(at) && dist_sq(at, other) < 45.0f * 45.0f) now.push_back(vehs[k]);
                }
            }
            const auto in = [](const std::vector<Ref>& list, Ref v) {
                return std::any_of(list.begin(), list.end(), [&](Ref o) { return same(o, v); });
            };
            for (const Ref v : now)
                if (!in(realTraffic, v)) A::SET_DISABLE_SUPERDUMMY(v, true);
            for (const Ref v : realTraffic)
                if (!in(now, v) && A::DOES_ENTITY_EXIST(v)) A::SET_DISABLE_SUPERDUMMY(v, false);
            realTraffic = std::move(now);
        }
#ifdef TWINPORT_TEST_HOOKS
        {   static bool lastP1NativeAim = false;
            if (p1NativeAim != lastP1NativeAim) {
                lastP1NativeAim = p1NativeAim;
                api->log(p1NativeAim ? "story_probe: test P1 native aim on" : "story_probe: test P1 native aim off");
            }
            // What the game itself says is under player 1's crosshair, where it points, and whether player 2 got hit.
            if (!clones.empty() && valid(clones[0].actor) && valid(player)) {
                static bool lastOnP2 = false;
                static int lastP2Health = -1;
                static std::uint64_t lastBearingLogMs = 0;
                const bool onP2 = A::IS_PLAYER_FREE_AIMING_AT_ENTITY(A::GET_PLAYER_INDEX(), clones[0].actor);
                if (onP2 != lastOnP2) {
                    lastOnP2 = onP2;
                    api->log(onP2 ? "story_probe: test P1 crosshair on P2" : "story_probe: test P1 crosshair off P2");
                }
                const int h = A::GET_ENTITY_HEALTH(clones[0].actor);
                if (h != lastP2Health) {
                    char line[96];
                    std::snprintf(line, sizeof(line), "story_probe: test P2 health %d -> %d", lastP2Health, h);
                    lastP2Health = h;
                    api->log(line);
                }
                if (p1NativeAim && tNow - lastBearingLogMs >= 250) {
                    lastBearingLogMs = tNow;
                    const Vec3 cc = A::GET_FINAL_RENDERED_CAM_COORD();
                    const Vec3 cr = A::GET_FINAL_RENDERED_CAM_ROT(2);
                    const Vec3 t = A::GET_ENTITY_COORDS(clones[0].actor, true);
                    const float camYaw = cr.z * 180.0f / kPi;  // this game returns camera rotations in radians
                    const float toYaw = std::atan2(-(t.x - cc.x), t.y - cc.y) * 180.0f / kPi;
                    float d = toYaw - camYaw;
                    while (d > 180.0f) d -= 360.0f;
                    while (d < -180.0f) d += 360.0f;
                    const float dist = std::sqrt((t.x - cc.x) * (t.x - cc.x) + (t.y - cc.y) * (t.y - cc.y));
                    char line[128];
                    std::snprintf(line, sizeof(line), "story_probe: test P2 bearing %.1f deg (left +) pitch %.1f dist %.1f",
                                  d, cr.x * 180.0f / kPi, dist);
                    api->log(line);
                }
            }
        }
#endif
        std::optional<Vec3> driverRotation;
        Ref driverVehicle{};
        const bool nativeWheel = driverCameraEnabled && hasControlPressed &&
            A::IS_CONTROL_PRESSED(0, joaat("INPUT_SELECT_WEAPON"));
        if (driverCameraEnabled && !secondView.on() && dynamicCameraSelected && allInSameVeh &&
            !p1NativeAim && !nativeWheel && !muteForMenu && !appearanceRequest && !g_demoTarget && !legacyDemo &&
            gameplayView && !cinematicView && screenFadedIn && hasGetSeat && hasForward && valid(playerVehicle)) {
            const Ref wheel = A::GET_PED_IN_VEHICLE_SEAT(playerVehicle, kDriverSeat);
            if (dispatched() && valid(wheel) && !same(wheel, player)) {
                const auto owner = std::find_if(clones.begin(), clones.end(), [&](const CloneSlot& clone) {
                    return same(clone.actor, wheel) && !clone.isDowned && tNow >= clone.leavePendingUntilMs;
                });
                if (owner != clones.end()) {
                    const auto slot = std::find(kControllerSlots.begin(), kControllerSlots.end(), owner->device);
                    if (slot != kControllerSlots.end() && owner->device != primaryPad && padConnected[slot - kControllerSlots.begin()]) {
                        const auto& input = padStates[slot - kControllerSlots.begin()].Gamepad;
                        const Vec3 forward = A::GET_ENTITY_FORWARD_VECTOR(playerVehicle);
                        if (dispatched() && finite(forward) && std::hypot(forward.x, forward.y) > 0.01f) {
                            const bool aiming = (input.wButtons & kXInputLeftShoulder) != 0;
                            const bool rear = !aiming && (input.wButtons & kXInputRightThumb) != 0;
                            driverVehicle = playerVehicle;
                            driverRotation = driverOrbit.update(wheel, playerVehicle, std::atan2(-forward.x, forward.y),
                                aiming ? 0.0f : normalize_stick(input.sThumbRX, kXInputRightDeadzone),
                                aiming ? 0.0f : normalize_stick(input.sThumbRY, kXInputRightDeadzone), rear, dt);
                        }
                    }
                }
            }
        }
        if (!driverRotation) driverOrbit = {};
        const bool useDynamicCamera = !secondView.on() && dynamicCameraSelected &&
            (!pauseForVehicle || driverRotation.has_value()) && groupPositions.size() >= 2 &&
            !p1NativeAim && (gameplayView || cinematicView) && (!hasScreenFade || A::IS_SCREEN_FADED_IN());
        if (coopCam.active && !useDynamicCamera) {
            coopCam.disable();
        }
        if (useDynamicCamera && !coopCam.active && tNow >= nextCameraAttemptMs) {
            if (coopCam.hasPose) {
                coopCam.resume();
            } else {
                const Vec3 gcam = A::GET_GAMEPLAY_CAM_COORD();
                if (finite(gcam)) {
                    const Vec3 grot = hasCamRot ? A::GET_GAMEPLAY_CAM_ROT(2) : Vec3{};
                    coopCam.enable(groupPositions, gcam, hasCamFov ? A::GET_GAMEPLAY_CAM_FOV() : 56.0f,
                                   hasCamRot && finite(grot), grot);
                }
            }
            nextCameraAttemptMs = tNow + 3000;
        }
        if (coopCam.active) {
            // Prevent cinematic black horizontal bars (idle cam / cinematic cam button) during Dynamic camera.
            // Pulse INPUT_LOOK_LR above the stick deadzone (0.35f) every 6s (or immediately when cinematicView fires)
            // so the game's idle timer actually resets even while the protagonist controller is idle/muted.
            if (hasDisableControl) {
                A::DISABLE_CONTROL_ACTION(0, joaat("INPUT_VEH_CIN_CAM"), true);
                A::DISABLE_CONTROL_ACTION(0, 0x53296B75u /* INPUT_INSPECT_ZOOM */, true);
            }
            // Player 1's right stick aims while LT is held: it must not also turn the shared camera, or the aim
            // (taken relative to the camera) keeps turning with it.
            const bool p1StickAiming = protCombat.wasAiming && !protCombat.usingKeyboard;
            // Each push is taken back on the next tick: always the same way, it slowly turned the camera by itself.
            if (hasSetCtrlVal && !p1StickAiming && (idleCamPokeBack || cinematicView || (tNow - lastIdleCamPokeMs >= 6000))) {
                const float side = idleCamPokeBack ? -1.0f : 1.0f;
                A::SET_CONTROL_VALUE_NEXT_FRAME(0, 0xA987235Fu /* INPUT_LOOK_LR */, side * 0.35f);
                A::SET_CONTROL_VALUE_NEXT_FRAME(0, 0xD2047988u /* INPUT_LOOK_UD */, side * 0.15f);
                idleCamPokeBack = !idleCamPokeBack;
                lastIdleCamPokeMs = tNow;
            }
            const bool wasRendering = coopCam.renderConfirmed;
            const bool followGameplayOrbit = gameplayView && !cinematicView && hasCamRot;
            const Vec3 grot = driverRotation ? *driverRotation :
                (followGameplayOrbit ? A::GET_GAMEPLAY_CAM_ROT(2) : Vec3{});
            const bool lookingBehind = !driverRotation && followGameplayOrbit && hasLookBehind &&
                A::IS_GAMEPLAY_CAM_LOOKING_BEHIND();
            coopCam.canProbe = hasShapeTest;
            coopCam.probeIgnore = driverRotation ? driverVehicle : player;
            coopCam.update(groupPositions, dt, driverRotation.has_value() ||
                (followGameplayOrbit && finite(grot) && !p1StickAiming), grot, lookingBehind);
            if (!wasRendering && coopCam.renderConfirmed) {
                update_hud_ready(clones, true, winmmPads);
            }
        }

        Vec3 nativeCamRot{0, 0, 0};
        bool hasNativeCamRot = false;
        if (!coopCam.renderConfirmed) {
            if (hasFinalCamRot) {
                nativeCamRot = A::GET_FINAL_RENDERED_CAM_ROT(2);
                hasNativeCamRot = finite(nativeCamRot);
            }
            if (!hasNativeCamRot && hasCamRot) {
                nativeCamRot = A::GET_GAMEPLAY_CAM_ROT(2);
                hasNativeCamRot = finite(nativeCamRot);
            }
        }

        Vec3 activeCamPos = coopCam.renderConfirmed
            ? coopCam.camPos
            : (hasFinalCamCoord ? A::GET_FINAL_RENDERED_CAM_COORD()
                                : (hasCamCoord ? A::GET_GAMEPLAY_CAM_COORD()
                                               : Vec3{ppos.x, ppos.y - 6.0f, ppos.z + 2.5f}));
        Vec3 activeLookAt = coopCam.renderConfirmed
            ? coopCam.lookAt
            : Vec3{ppos.x, ppos.y, ppos.z + 0.55f};

        if (!storyScene && tNow - lastAiLockMs >= 1000) {
            lastAiLockMs = tNow;
            // Give player 1 back to friendly fire once nobody shares the team (or the player ped changed).
            if (valid(ffPlayer) && (clones.empty() || !same(ffPlayer, player))) {
                if (hasNoFriendlyDmg && A::DOES_ENTITY_EXIST(ffPlayer))
                    A::SET_ENTITY_CAN_BE_DAMAGED_BY_RELATIONSHIP_GROUP(ffPlayer, true, ffGroup);
                ffPlayer = {};
            }
            for (const auto& c : clones) {
                lock_clone_ai(c.actor, player, c.usesNpcAppearance);
            }
        }

        // Camera 2D basis shared by all clones this tick
        float camFx = 0.0f, camFy = 1.0f, camRx = 1.0f, camRy = 0.0f;
        if (coopCam.renderConfirmed) {
            coopCam.get_movement_basis(camFx, camFy, camRx, camRy);
        } else if (!hasNativeCamRot || !get_cam_rot_basis_2d(nativeCamRot, camFx, camFy, camRx, camRy)) {
            get_screen_2d_basis_from_view(activeCamPos, activeLookAt, player, hasForward, camFx, camFy, camRx, camRy);
        }

        // Delayed weapon sync after a clone shares a ground pickup with the protagonist
        if (pendingTeamWeaponSyncAtMs && tNow >= pendingTeamWeaponSyncAtMs) {
            pendingTeamWeaponSyncAtMs = 0;
            const auto protWeapons = collect_ped_weapons(player, hasHasWeapon, hasGetCurWpn, hasBestWpn, hasHeldWpn);
            for (auto& ally : clones) {
                for (const std::uint32_t w : protWeapons) push_unique_weapon(ally.extraWeapons, w);
            }
        }

        // --- Protagonist auto-aim (active ONLY when Dynamic camera is active) ---
        const bool protOnFoot = valid(player) && (!hasInVeh || !A::IS_PED_IN_ANY_VEHICLE(player, false, false, true));
        const bool protDeadNow = valid(player) && ((hasIsDead && A::IS_ENTITY_DEAD(player)) ||
                                                   (hasPedDead && A::IS_PED_DEAD_OR_DYING(player, true)));
        const std::uint32_t protCurWpn = valid(player) ? clone_current_weapon(player, hasGetCurWpn, hasHeldWpn) : 0;
        // Player 1 keeps the game's own aim (see p1NativeAim): the scripted lock-on below no longer runs for them.
        const bool protCustomAimActive = false && coopCam.active && !menuBlocksGameplay && !g_demoTarget &&
                                         protOnFoot && !protDeadNow && finite(ppos) && is_firearm_weapon(protCurWpn);
#ifdef TWINPORT_TEST_HOOKS
        {   // Test build only: what player 1's aim does, once a second.
            static std::uint64_t lastAimLogMs = 0;
            if (tNow - lastAimLogMs >= 1000) {
                lastAimLogMs = tNow;
                char line[300];
                std::snprintf(line, sizeof(line),
                    "story_probe: test aim ctrl=%d norm=%.2f aimcam=%d free=%d cam=%d menu=%d foot=%d dead=%d wpn=%08X active=%d aiming=%d kb=%d pad=%d lock=%d tgt=%.1f %.1f %.1f",
                    has("IS_CONTROL_PRESSED") && A::IS_CONTROL_PRESSED(0, 0xF84FA74Fu),
                    has("GET_CONTROL_NORMAL") ? A::GET_CONTROL_NORMAL(0, 0xF84FA74Fu) : -1.0f,
                    hasAimCamActive && A::IS_AIM_CAM_ACTIVE(),
                    hasPlayerFreeAim && A::IS_PLAYER_FREE_AIMING(A::GET_PLAYER_INDEX()),
                    coopCam.active, menuBlocksGameplay, protOnFoot, protDeadNow, protCurWpn, protCustomAimActive,
                    protCombat.wasAiming, autoProtUsesKeyboard, static_cast<int>(primaryPad), valid(protCombat.aimLock),
                    protCombat.lastAimTarget.x, protCombat.lastAimTarget.y, protCombat.lastAimTarget.z);
                api->log(line);
            }
        }
#endif
        if (protCustomAimActive) {
            // Suppress native aim/attack inputs & player firing while Dynamic camera is active:
            // eliminates the white center crosshair, stops the native aim cam from pointing at the sky,
            // and prevents stray native bullets.
            if (hasDisableControl) {
                A::DISABLE_CONTROL_ACTION(0, 0xF84FA74Fu /* INPUT_AIM */, true);
                A::DISABLE_CONTROL_ACTION(0, 0x07CE1E61u /* INPUT_ATTACK */, true);
                A::DISABLE_CONTROL_ACTION(0, 0x406ADFAEu /* INPUT_ACCURATE_AIM */, true);
                A::DISABLE_CONTROL_ACTION(0, 0xF8982F00u /* INPUT_INTERACT_LOCKON */, true);
            }
            if (hasDisableFiring) {
                A::DISABLE_PLAYER_FIRING(static_cast<std::uint64_t>(A::GET_PLAYER_INDEX()), true);
            }
            float pMoveFwd = 0.0f, pMoveRight = 0.0f;
            float pStickR = 0.0f, pStickU = 0.0f;
            bool pAimInput = false;
            bool pFireInput = false;
            const InputDevice protActiveDev = (autoProtUsesKeyboard || primaryPad == InputDevice::Keyboard)
                ? InputDevice::Keyboard : primaryPad;
            protCombat.usingKeyboard = (protActiveDev == InputDevice::Keyboard);
            bool switchLeftDown = false, switchRightDown = false;
            if (protActiveDev == InputDevice::Keyboard) {
                const bool ctrl = key_down(kVkCtrl);
                pMoveFwd = (key_down(kVkW) ? 1.0f : 0.0f) - (key_down(kVkS) ? 1.0f : 0.0f);
                pMoveRight = (key_down(kVkD) ? 1.0f : 0.0f) - (key_down(kVkA) ? 1.0f : 0.0f);
                pAimInput = !ctrl && key_down(kVkRButton);
                pFireInput = !ctrl && key_down(kVkLButton);
                // The mouse turns the camera: aim where it looks, as in solo (0.5 = a direction, below the
                // 0.6 that would re-pick the target every 250 ms and undo Q/E).
                pStickU = 0.5f;
                switchLeftDown = !ctrl && key_down('Q');
                switchRightDown = !ctrl && key_down('E');
            } else if (protActiveDev == InputDevice::Pad0 || protActiveDev == InputDevice::Pad1 ||
                       protActiveDev == InputDevice::Pad2 || protActiveDev == InputDevice::Pad3) {
                const int slot = protActiveDev == InputDevice::Pad0 ? 0 : static_cast<int>(protActiveDev) - 1;
                if (padConnected[slot]) {
                    const auto& gp = padStates[slot].Gamepad;
                    pMoveRight = normalize_stick(gp.sThumbLX, kXInputLeftDeadzone);
                    pMoveFwd = normalize_stick(gp.sThumbLY, kXInputLeftDeadzone);
                    pStickR = normalize_stick(gp.sThumbRX, kXInputRightDeadzone);
                    pStickU = normalize_stick(gp.sThumbRY, kXInputRightDeadzone);
                    pAimInput = gp.bLeftTrigger > 60;
                    pFireInput = gp.bRightTrigger > 80;
                    switchLeftDown = (gp.wButtons & kXInputLeftShoulder) != 0;
                    switchRightDown = (gp.wButtons & kXInputRightShoulder) != 0;
                }
            } else if (protActiveDev == InputDevice::Joy0 || protActiveDev == InputDevice::Joy1 ||
                       protActiveDev == InputDevice::Joy2 || protActiveDev == InputDevice::Joy3) {
                const int j = static_cast<int>(protActiveDev) - static_cast<int>(InputDevice::Joy0);
                if (winmmPads[j].connected) {
                    pMoveRight = normalize_u16_axis(winmmPads[j].state.dwXpos, 0.22f);
                    pMoveFwd = -normalize_u16_axis(winmmPads[j].state.dwYpos, 0.22f);
                    pStickR = normalize_u16_axis(winmmPads[j].state.dwZpos, 0.22f);
                    pStickU = -normalize_u16_axis(winmmPads[j].state.dwRpos, 0.22f);
                    pAimInput = (winmmPads[j].state.dwButtons & (1u << 6)) != 0;
                    pFireInput = (winmmPads[j].state.dwButtons & (1u << 7)) != 0;
                    switchLeftDown = (winmmPads[j].state.dwButtons & (1u << 4)) != 0;
                    switchRightDown = (winmmPads[j].state.dwButtons & (1u << 5)) != 0;
                }
            }
            const int manualSwitchDir =
                (switchRightDown && !protCombat.prevSwitchRight) ? 1 :
                ((switchLeftDown && !protCombat.prevSwitchLeft) ? -1 : 0);
            protCombat.prevSwitchLeft = switchLeftDown;
            protCombat.prevSwitchRight = switchRightDown;

            if (pAimInput || pFireInput) {
                const bool freshAim = !protCombat.wasAiming;
                protCombat.wasAiming = true;
                if (hasDisableControl && protActiveDev != InputDevice::Keyboard) {
                    A::DISABLE_CONTROL_ACTION(0, 0xA987235Fu /* INPUT_LOOK_LR */, true);
                    A::DISABLE_CONTROL_ACTION(0, 0xD2047988u /* INPUT_LOOK_UD */, true);
                }
                float pAimDx = camFx, pAimDy = camFy;
                const Ref target = update_aim_lock(
                    protCombat.aimLock, protCombat.lastSwitchMs, player, ppos,
                    pStickR, pStickU, camFx, camFy, camRx, camRy,
                    45.0f, player, clones, hasForward, hasIsDead, tNow, pAimDx, pAimDy, manualSwitchDir);
                // When no target is locked, aim horizontally straight ahead (never at the sky!)
                Vec3 aimPos{ppos.x + pAimDx * 25.0f, ppos.y + pAimDy * 25.0f, ppos.z + 0.45f};
                if (valid(target)) {
                    const Vec3 tp = target_aim_point(target, hasHumanPed);
                    if (finite(tp)) aimPos = tp;
                }
                const float aimHdg = wrap_rad(std::atan2(-(aimPos.x - ppos.x), aimPos.y - ppos.y));
                if (hasDesHeading) A::SET_PED_DESIRED_HEADING(player, aimHdg);
                if (hasHeading) A::SET_ENTITY_HEADING(player, aimHdg);

                if (hasAimWalkTask) {
                    const bool walking = (pMoveFwd * pMoveFwd + pMoveRight * pMoveRight) > 0.08f;
                    Vec3 go = ppos;
                    float aimSpeed = 0.0f;
                    if (walking) {
                        float mdx = camFx * pMoveFwd + camRx * pMoveRight;
                        float mdy = camFy * pMoveFwd + camRy * pMoveRight;
                        float mlen = std::hypot(mdx, mdy);
                        if (mlen > 0.001f) { mdx /= mlen; mdy /= mlen; }
                        go = Vec3{ppos.x + mdx * 3.0f, ppos.y + mdy * 3.0f, ppos.z};
                        aimSpeed = 1.0f;
                    } else {
                        float adx = aimPos.x - ppos.x, ady = aimPos.y - ppos.y;
                        float an = std::max(0.1f, std::hypot(adx, ady));
                        go = Vec3{ppos.x + (adx / an) * 20.0f, ppos.y + (ady / an) * 20.0f, ppos.z};
                        aimSpeed = 0.0f;
                    }
                    const bool goMoved = (std::fabs(go.x - protCombat.lastAimGo.x) + std::fabs(go.y - protCombat.lastAimGo.y)) > (walking ? 1.0f : 6.0f);
                    const bool aimMoved = (std::fabs(aimPos.x - protCombat.lastAimTarget.x) + std::fabs(aimPos.y - protCombat.lastAimTarget.y) + std::fabs(aimPos.z - protCombat.lastAimTarget.z)) > 1.0f;
                    if (freshAim || walking != protCombat.lastAimWalking || goMoved || aimMoved || (tNow - protCombat.lastAimTaskMs >= 2500)) {
                        A::TASK_GO_TO_COORD_WHILE_AIMING_AT_COORD(player, go, aimPos, aimSpeed, 0.5f, 0, 0, 0, Ref{});
                        protCombat.lastAimTaskMs = tNow;
                        protCombat.lastAimGo = go;
                        protCombat.lastAimTarget = aimPos;
                        protCombat.lastAimWalking = walking;
                    }
                }
                if (pFireInput) {
                    fire_assisted_bullet(player, protCurWpn, aimPos, protCombat.lastShotMs, tNow,
                                         hasWpnGroup, hasShootIgnore, hasShootBullet);
                }
            } else {
                if (protCombat.wasAiming) {
                    protCombat.wasAiming = false;
                    if (hasClearTask) A::CLEAR_PED_TASKS(player, false, false);
                }
                protCombat.aimLock = {};
            }
        } else {
            if (protCombat.wasAiming && valid(player)) {
                protCombat.wasAiming = false;
                if (hasClearTask) A::CLEAR_PED_TASKS(player, false, false);
            }
            protCombat.aimLock = {};
            protCombat.targetingModeSet = false;
        }

#ifdef TWINPORT_TEST_HOOKS
        // Test build only, never shipped: player 1's first LT arms them so the aim can be checked.
        static bool testArmedP1 = false;
        for (std::size_t pad = 0; pad < kControllerSlots.size(); ++pad) {
            if (!testArmedP1 && kControllerSlots[pad] == primaryPad && padConnected[pad] &&
                padStates[pad].Gamepad.bLeftTrigger > 100 && hasGiveWpnCol && valid(player)) {
                A::_GIVE_WEAPON_COLLECTION_TO_PED(player, 0x0541F4BDu, 0x066532DDu);
                // Draw it too: with a holstered gun, LT only looks around ("Inspect") and never aims.
                const std::uint32_t best = hasBestWpn ? A::GET_BEST_PED_WEAPON(player, false, true) : 0;
                if (hasSetWeapon && is_firearm_weapon(best)) A::SET_CURRENT_PED_WEAPON(player, best, true, 0, false, false, 4);
                testArmedP1 = true;
                api->log("story_probe: test hook armed player 1");
            }
        }
        // Test build only: BACK on controller 4 sends the nearest passer-by at player 1, to check the aim assist.
        static bool testBackWas = false;
        static Ref testFoe{};
        // The control pad is the connected XInput pad no player uses (its slot depends on what else is plugged in).
        int ctlPad = -1;
        for (int k = 0; k < 4 && ctlPad < 0; ++k)
            if (padConnected[k] && kControllerSlots[k] != primaryPad &&
                std::none_of(clones.begin(), clones.end(), [&](const CloneSlot& o) { return o.device == kControllerSlots[k]; }))
                ctlPad = k;
        const auto ctlHeld = [&](std::uint16_t b) { return ctlPad >= 0 && (padStates[ctlPad].Gamepad.wButtons & b) != 0; };
        const bool testBack = ctlHeld(kXInputBack);
        // F11 (keyboard, for four players with no pad left over; F9 is VODKA's performance overlay): a wave of six, each sent at players 2-4 in turn.
        static KeyEdge testF11{0x7A};
        const bool testWave = testF11.pressed();
        if (((testBack && !testBackWas) || testWave) && hasCombatPed && valid(player)) {
            std::vector<Ref> waveTargets;  // players 2-4 (player 1 may be an idle pad in the test)
            for (const auto& o : clones)
                if (valid(o.actor) && A::DOES_ENTITY_EXIST(o.actor)) waveTargets.push_back(o.actor);
            if (waveTargets.empty()) waveTargets.push_back(player);
            int sentCount = 0;
            const Vec3 pp = A::GET_ENTITY_COORDS(player, true);
            Ref any{};
            float bestD = 40.0f;
            const std::vector<Ref> peds = world_peds();
            const int n = static_cast<int>(peds.size());
            for (int k = 0; k < n && k < static_cast<int>(peds.size()); ++k) {
                const Ref q = peds[k];
                if (!valid(q) || is_teammate(q, player, clones, {}) || A::IS_ENTITY_DEAD(q)) continue;
                const Vec3 qp = A::GET_ENTITY_COORDS(q, true);
                const float d = std::hypot(qp.x - pp.x, qp.y - pp.y);
                if (d < bestD) { bestD = d; any = q; }
            }
            {
                int near = 0, teammates = 0;
                float nearest = 1e9f;
                for (const Ref q : peds) {
                    if (!valid(q)) continue;
                    if (is_teammate(q, player, clones, {})) { ++teammates; continue; }
                    const Vec3 qp = A::GET_ENTITY_COORDS(q, true);
                    const float d = std::hypot(qp.x - pp.x, qp.y - pp.y);
                    nearest = std::min(nearest, d);
                    if (d < 40.0f) ++near;
                }
                alignas(16) std::uint64_t cp[2] = {};
                const bool gotClosest = A::GET_CLOSEST_PED(pp, 40.0f, true, true, shvi_p2u(cp), false, false, true, -1);
                Ref closest{};
                std::memcpy(&closest, cp, std::min(sizeof(closest), sizeof(cp)));
                char dl[200];
                std::snprintf(dl, sizeof(dl), "story_probe: test hook peds=%zu teammates=%d within40=%d nearest=%.1f closest_native=%d valid=%d",
                              peds.size(), teammates, near, nearest, gotClosest ? 1 : 0, valid(closest) ? 1 : 0);
                api->log(dl);
                if (!valid(any) && gotClosest && valid(closest) && !is_teammate(closest, player, clones, {})) any = closest;
            }
            // A passer-by sent at P1 flees and never counts as hostile; put it in a group that hates the team.
            const auto make_hostile = [&](Ref q) {
                if (hasGetRelGroup && hasSetRelGroup && hasSetRelBetween) {
                    const std::uint32_t team = A::GET_PED_RELATIONSHIP_GROUP_HASH(player), foes = joaat("HATES_PLAYER");
                    A::SET_PED_RELATIONSHIP_GROUP_HASH(q, foes);
                    A::SET_RELATIONSHIP_BETWEEN_GROUPS(5, foes, team);
                    A::SET_RELATIONSHIP_BETWEEN_GROUPS(5, team, foes);
                }
                // The group change alone leaves them fleeing; having hurt P1 (1 point) is what the team's hostility check reads.
                if (hasApplyDmg) A::APPLY_DAMAGE_TO_PED(player, 1, 0, q, false, joaat("WEAPON_UNARMED"));
                if (hasBlockAI) A::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(q, true);
                const Ref at = testWave ? waveTargets[static_cast<std::size_t>(sentCount) % waveTargets.size()] : player;
                ++sentCount;
                A::TASK_COMBAT_PED(q, at, 0, 0, 0, 0);
            };
            if (valid(any)) {
                if (hasGiveWpnCol) A::_GIVE_WEAPON_COLLECTION_TO_PED(any, 0x0541F4BDu, 0x066532DDu);
                make_hostile(any);
                testFoe = any;
                api->log("story_probe: test hook sent a passer-by at player 1");
                // Two more, so target selection and switching can be checked.
                int extra = 0;
                std::vector<Ref> sentFoes{any};
                for (int round = 0; round < (testWave ? 5 : 2); ++round) {
                    Ref next{};
                    float nd = 45.0f;
                    for (const Ref q : peds) {
                        if (!valid(q) || is_teammate(q, player, clones, {}) || A::IS_ENTITY_DEAD(q) ||
                            std::any_of(sentFoes.begin(), sentFoes.end(), [&](Ref r) { return same(q, r); })) continue;
                        const Vec3 qp = A::GET_ENTITY_COORDS(q, true);
                        const float d = std::hypot(qp.x - pp.x, qp.y - pp.y);
                        if (d < nd) { nd = d; next = q; }
                    }
                    if (!valid(next)) break;
                    if (hasGiveWpnCol) A::_GIVE_WEAPON_COLLECTION_TO_PED(next, 0x0541F4BDu, 0x066532DDu);
                    make_hostile(next);
                    sentFoes.push_back(next);
                    ++extra;
                }
                char sent[96];
                std::snprintf(sent, sizeof(sent), "story_probe: test hook sent %d more", extra);
                api->log(sent);
            } else {
                api->log("story_probe: test hook found nobody to send");
            }
        }
        testBackWas = testBack;
        // Test build only: D-pad up on controller 4 cycles the aim mode of players 2 to 4.
        static bool testUpWas = false;
        const bool testUp = ctlHeld(kXInputDpadUp);
        if (testUp && !testUpWas) {
            rules.aimMode = coop_aim::next(rules.aimMode);
            api->log((std::string("story_probe: test hook aim mode ") + coop_aim::kModeKeys[static_cast<int>(rules.aimMode)]).c_str());
        }
        testUpWas = testUp;
#endif
        const bool realAmmo = hasAmmoStock && !rules.unlimitedAmmo;
        // TWINPORT_AMMO_TRACE=1: each player's weapon in hand and stock per weapon owned, one line per change.
        if (ammo_trace_enabled() && hasAmmoStock) {
            static std::uint64_t stockTraceAt = 0;
            static std::string stockTraceLast;
            if (tNow - stockTraceAt >= 250) {
                stockTraceAt = tNow;
                std::string line = "coop stock:";
                char part[64];
                const auto add = [&](int number, Ref ped) {
                    if (!valid(ped) || !A::DOES_ENTITY_EXIST(ped)) return;
                    std::snprintf(part, sizeof(part), " P%d hand %08X", number, clone_current_weapon(ped, hasGetCurWpn, hasHeldWpn));
                    line += part;
                    for (const std::uint32_t weapon : collect_ped_weapons(ped, hasHasWeapon, hasGetCurWpn, hasBestWpn, hasHeldWpn)) {
                        const std::uint32_t type = A::GET_PED_AMMO_TYPE_FROM_WEAPON(ped, weapon);
                        if (!type) continue;
                        std::snprintf(part, sizeof(part), " %08X/%08X=%d", weapon, type, A::GET_PED_AMMO_BY_TYPE(ped, type));
                        line += part;
                    }
                };
                add(1, player);
                for (const auto& o : clones) add(static_cast<int>(o.slotId) + 2, o.actor);
                if (line != stockTraceLast) api->log((stockTraceLast = line).c_str());
            }
        }
        {
            tryRise.poll(tNow);
            const bool fights = rules.friendlyFire && !clones.empty() && !storyScene && valid(player);
            const bool dead = valid(player) && ((hasIsDead && A::IS_ENTITY_DEAD(player)) ||
                                                (hasPedDead && A::IS_PED_DEAD_OR_DYING(player, true)));
            const auto by_teammate = [&](auto&& test) {
                return std::any_of(clones.begin(), clones.end(), [&](const CloneSlot& c) { return valid(c.actor) && test(c.actor); });
            };
            const int health = fights && hasHealthRead ? A::GET_ENTITY_HEALTH(player) : 0;
            const int most = fights && hasHealthRead ? std::max(1, A::GET_ENTITY_MAX_HEALTH(player, false)) : 1;
            if (fights && !p1Down.down && same(p1Down.ped, player) && health < p1Down.health && hasDamagedBy &&
                by_teammate([&](Ref a) { return A::HAS_ENTITY_BEEN_DAMAGED_BY_ENTITY(player, a, true, true); })) {
                g_p1Fall.loss = std::max(g_p1Fall.loss * 0.8f, static_cast<float>(p1Down.health - health) / most);
                A::CLEAR_ENTITY_LAST_DAMAGE_ENTITY(player);
                if (!dead && health <= most / 5) g_p1Fall.asked = true;  // fists, a car: the next one would kill
            }
            if (!p1Down.down && fights && dead && hasDeathSource && hasResurrect && tryRise.allowed()) {
                const Ref by = A::GET_PED_SOURCE_OF_DEATH(player);
                if (valid(by) && by_teammate([&](Ref a) { return same(a, by); })) {
                    // Killed all the same (an explosion, a hit of unknown strength): back at once, before the game
                    // sends them to hospital.
                    tryRise.begin(tNow);
                    A::RESURRECT_PED(player);
                    pendingRespawnReunite = false;
                    drop_player_one(player, playerInVeh);
                }
            } else if (g_p1Fall.asked && !p1Down.down && fights && !dead) {
                drop_player_one(player, playerInVeh);
            }
            g_p1Fall.asked = false;
            if (p1Down.down) {
                bool anyone = false, helped = false;
                for (std::size_t i = 0; i < clones.size(); ++i) {
                    if (clones[i].isDowned) continue;
                    anyone = true;
                    helped |= !cloneInVehList[i] && finite(clonePositions[i]) && finite(ppos) &&
                        dist_sq(clonePositions[i], ppos) < coop_health::kReviveRange * coop_health::kReviveRange;
                }
                p1Down.percent = coop_health::revive_step(p1Down.helpMs, helped, tNow);
                const auto age = tNow - p1Down.sinceMs;
                if (!fights || !same(p1Down.ped, player) || p1Down.percent >= 100 ||
                    (rules.autoRevive && age >= kAutoReviveDelayMs) || (!anyone && age >= 8000)) {
                    raise_player_one();
                } else if (hasDisableControl) {
                    for (const char* control : {"INPUT_MOVE_LR", "INPUT_MOVE_UD", "INPUT_ATTACK", "INPUT_AIM", "INPUT_JUMP",
                                                "INPUT_SPRINT", "INPUT_ENTER", "INPUT_COVER", "INPUT_DUCK", "INPUT_RELOAD",
                                                "INPUT_SELECT_WEAPON", "INPUT_MELEE_ATTACK", "INPUT_INTERACT_LOCKON"})
                        A::DISABLE_CONTROL_ACTION(0, joaat(control), true);
                }
            } else if (p1Down.safeUntilMs && tNow >= p1Down.safeUntilMs) {
                p1Down.safeUntilMs = 0;
                if (hasInvincible && valid(p1Down.ped) && A::DOES_ENTITY_EXIST(p1Down.ped)) A::SET_ENTITY_INVINCIBLE(p1Down.ped, false);
            }
            if (!p1Down.down) {
                if (valid(player) && !p1Down.safeUntilMs) p1Down.ped = player;
                p1Down.health = fights && hasHealthRead ? A::GET_ENTITY_HEALTH(player) : 0;
            }
            g_p1Fall.ped = player;
            g_p1Fall.watch = fights && !p1Down.down && !dead && !playerInVeh && !p1Down.safeUntilMs && hasHealthRead;
        }

        for (std::size_t i = 0; i < clones.size(); ++i) {
            auto& c = clones[i];
            if (storyScene) continue;  // the game plays its scene: no order to anyone
            if (c.regroupAtMs && tNow >= c.regroupAtMs) {
                c.regroupAtMs = 0;
                const Vec3 spot = spot_near_player(player, hasForward, static_cast<int>(c.slotId));
                if (finite(clonePositions[i]) && finite(ppos) && finite(spot) && dist_sq(clonePositions[i], ppos) > 60.0f * 60.0f)
                    A::SET_ENTITY_COORDS(c.actor, spot, false, false, false, false, -1.0f);
                    c.guardFreeUntilMs = tNow + 2000;
            }

            // Keep downed clones dead until the player manually revives them from the Co-op menu
            // (reviving uses RESURRECT_PED on the exact same entity, preserving any stolen NPC skin).
#ifdef TWINPORT_TEST_HOOKS
            // Test build only, never shipped: holding BACK on a player's own controller knocks that player down.
            for (int k = 0; k < 4; ++k)
                if (!c.isDowned && kControllerSlots[k] == c.device && padConnected[k] &&
                    (padStates[k].Gamepad.wButtons & kXInputBack) != 0 && hasSetHealth)
                    A::SET_ENTITY_HEALTH(c.actor, 0, Ref{}, false, false);
#endif
            // TwinPort Remote: motor levels for the network player's own pad, sent by the host to its client.
            if (remoteSlot >= 0 && kControllerSlots[remoteSlot] == c.device) {
                static int lastHp = -1;
                static std::uint64_t seenShot = 0, until = 0;
                static std::uint8_t low = 0, high = 0;
                const int hp = hasHealthRead ? A::GET_ENTITY_HEALTH(c.actor) : -1;
                if (lastHp >= 0 && hp >= 0 && hp < lastHp) {  // hit: strong, longer when it hurts more
                    low = 120;
                    high = static_cast<std::uint8_t>(std::min(255, 80 + (lastHp - hp) * 4));
                    until = tNow + 220;
                }
                if (c.lastShotMs != seenShot) {  // own shot: short kick, never over a hit
                    if (seenShot != 0 && tNow >= until) {
                        low = 110;
                        high = 40;
                        until = tNow + 90;
                    }
                    seenShot = c.lastShotMs;
                }
                lastHp = hp;
                const bool on = tNow < until;
                const auto vehicleRumble = same(remoteRumbleDriver, c.actor) ? inputBridge.TitleRumble() : 0;
                coop_input::WriteRemoteRumble(
                    std::max<std::uint8_t>(on ? low : 0, static_cast<std::uint8_t>(vehicleRumble)),
                    std::max<std::uint8_t>(on ? high : 0, static_cast<std::uint8_t>(vehicleRumble >> 8)));
            }
            bool isDead = (hasIsDead && A::IS_ENTITY_DEAD(c.actor)) ||
                          (hasPedDead && A::IS_PED_DEAD_OR_DYING(c.actor, true));
            if (isDead) {
                if (weaponWheelEnabled) c.weaponWheel = {};
                if (!c.isDowned) {
                    c.isDowned = true;
                    c.deadSinceMs = tNow;
                    c.wasMoving = false;
                    c.wasAiming = false;
                    c.underCloseAttack = false;
                    c.lastAimLock = {};
                    clear_clone_veh_target(c);
                    char msg[96];
                    std::snprintf(msg, sizeof(msg), "Player %zu is down: stand beside them to revive", c.slotId + 2);
                    set_status(msg);
                    api->log("story_probe: player down, waiting for a teammate or the Co-op menu");
                    continue;
                }
                // A living teammate on foot beside the downed player stands them back up on the spot.
                const bool p1Alive = valid(player) && !(hasIsDead && A::IS_ENTITY_DEAD(player));
                bool helped = false;
                if (finite(clonePositions[i])) {
                    const float r2 = coop_health::kReviveRange * coop_health::kReviveRange;
                    helped = p1Alive && !playerInVeh && finite(ppos) && dist_sq(ppos, clonePositions[i]) < r2;
                    for (std::size_t j = 0; !helped && j < clones.size(); ++j)
                        helped = j != i && !clones[j].isDowned && !cloneInVehList[j] && finite(clonePositions[j]) &&
                                 dist_sq(clonePositions[j], clonePositions[i]) < r2;
                }
                c.revivePercent = coop_health::revive_step(c.reviveHelpSinceMs, helped, tNow);
                if (c.revivePercent >= 100) {
                    revive_clone(c, player, true);
                    api->log("story_probe: player revived by a teammate");
                } else if (rules.autoRevive && tNow - c.deadSinceMs >= kAutoReviveDelayMs && p1Alive) {
                    revive_clone(c, player, false);
                }
                continue;
            } else if (c.isDowned && tNow >= c.reviveGraceUntilMs) {
                c.isDowned = false;
                c.deadSinceMs = 0;
            }
            if (tNow < c.reviveGraceUntilMs) {
                if (weaponWheelEnabled) c.weaponWheel = {};
                continue;
            }

            Vec3 cpos = clonePositions[i];
            bool inVeh = cloneInVehList[i];

            // Retry equipping the best weapon as the async GTA VI loadout finishes streaming into the clone's hands
            if (tNow < c.pendingEquipUntilMs && tNow - c.lastEquipTryMs >= 500) {  // not every tick: the hands restart each time
                c.lastEquipTryMs = tNow;
                const std::uint32_t bestNow = hasBestWpn ? A::GET_BEST_PED_WEAPON(c.actor, false, true) : 0;
                const std::uint32_t curW = clone_current_weapon(c.actor, hasGetCurWpn, hasHeldWpn);
                const std::uint32_t wanted = c.pendingEquipWeapon;
                if (is_firearm_weapon(wanted) && hasHasWeapon && A::HAS_PED_GOT_WEAPON(c.actor, wanted, 0, false)) {
                    // The one asked for has come: not the "best" of the loadout that brought it.
                    c.lastEquippedWeapon = wanted;
                    c.weaponIdx = 0;
                    if (curW == wanted) c.pendingEquipUntilMs = 0;
                    else if (hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, wanted, true, 0, false, false, 4);
                } else if (is_firearm_weapon(wanted) && hasHasWeapon && c.pendingEquipUntilMs - tNow > 5000) {
                    // still on its way
                } else if (is_firearm_weapon(bestNow)) {
                    // The loadout brought another one: that is what they carry, and what their bag says.
                    if (auto& bag = bags[c.slotId]; is_firearm_weapon(wanted) && wanted != bestNow && bag.held == wanted && coop_inventory::find(bestNow)) {
                        api->log(("story_probe: asked for " + std::string(weapon_display_name(wanted)) + ", the loadout brought " + weapon_display_name(bestNow)).c_str());
                        if (!bag.entry(bestNow)) bag.add(bestNow, bag.entry(wanted) ? bag.entry(wanted)->ammo : 45);
                        bag.weapons.erase(std::remove_if(bag.weapons.begin(), bag.weapons.end(), [&](const auto& e) { return e.weapon == wanted; }), bag.weapons.end());
                        bag.held = bestNow;
                        bag.dirty = true;
                        c.pendingEquipWeapon = bestNow;
                    }
                    c.lastEquippedWeapon = bestNow;
                    if (curW != bestNow && hasSetWeapon) {
                        A::SET_CURRENT_PED_WEAPON(c.actor, bestNow, true, 0, false, false, 4);
                    } else if (curW == bestNow) {
                        c.pendingEquipUntilMs = 0;
                    }
                } else if (is_firearm_weapon(c.pendingEquipWeapon) && curW != c.pendingEquipWeapon && hasSetWeapon) {
                    A::SET_CURRENT_PED_WEAPON(c.actor, c.pendingEquipWeapon, true, 0, false, false, 4);
                }
            }

            if (!g_bareHands && has("_GET_DEFAULT_UNARMED_WEAPON_HASH")) {
                g_bareHands = A::_GET_DEFAULT_UNARMED_WEAPON_HASH(c.actor);
                char line[80];
                std::snprintf(line, sizeof(line), "story_probe: bare hands are %08X", g_bareHands);
                api->log(line);
                if (!g_bareHands) g_bareHands = joaat("WEAPON_UNARMED");
            }
            // What lies near, for the line on their screen.
            if (finite(cpos)) remember_armed(cpos);
            if (!inVeh && clonePickupsEnabled && !menu.IsOpen() && finite(cpos)) look_around(c, cpos);
            else nears[c.slotId] = {};
            // Periodically re-assert AI lock so ambient/traffic AI never reclaims a disguised NPC clone
            if (tNow - c.lastAiLockMs >= 1000) {
                c.lastAiLockMs = tNow;
                lock_clone_ai(c.actor, player, c.usesNpcAppearance);
            }

            if (inVeh != c.wasInVeh) {
                c.wasInVeh = inVeh;
                // 4PlayersCoop v2.1.0 (vyksav, 07e2114): drop stale aim ownership on seat transitions.
                c.passengerAimVehicle = {};
                c.passengerAimSeat = -2;
                c.wasAiming = false;
                c.lastAimLock = {};
                c.shotTarget = {};
                c.leavePendingUntilMs = 0;
                c.lastDrivenVehicle = {};
                if (inVeh) {
#ifdef TWINPORT_TEST_HOOKS
                    {
                        char vb[160];
                        std::snprintf(vb, sizeof(vb), "story_probe: test veh P%zu inside target_seat=%d walk=%d",
                                      i + 2, c.targetSeat, valid(c.targetVeh) ? 1 : 0);
                        api->log(vb);
                    }
#endif
                    c.enteredVehAtMs = tNow;
                    c.wasMoving = false;
                    if (hasMoveRate) A::SET_PED_MOVE_RATE_OVERRIDE(c.actor, 1.0f);
                    clear_clone_veh_target(c);
                }
            }

            sync_bag(c, realAmmo);
            remember_trunk(player, !storyScene && !protDeadOrBusted && !p1Down.down);
            watch_drops(player, !storyScene && !protDeadOrBusted && !p1Down.down);
            const bool reloadHoldsBody = tick_reload(c, tNow, inVeh);
            // The blow is over: the fight is the game's, and would go on by itself.
            if (c.meleeUntilMs && tNow >= c.meleeUntilMs) {
                c.meleeUntilMs = 0;
                if (!inVeh) {
                    clear_npc_behavior(c.actor);
                    if (hasStand) A::TASK_STAND_STILL(c.actor, -1);
                }
                c.wasMoving = false;
            }
            if (c.meleeBack && tNow >= c.meleeUntilMs + 500) {
                const std::uint32_t back = c.meleeBack;
                c.meleeBack = 0;
                if (!inVeh && ped_has(c, back) && hasSetWeapon) A::SET_CURRENT_PED_WEAPON(c.actor, back, true, 0, false, false, 4);
            }
            const InputDevice device = legacyDemo
                ? demo_device(c.slotId, g_demoTarget, primaryPad, clones)
                : g_demoTarget == c.slotId + 1 ? primaryPad : c.device;
            CloneInput in = muteForMenu || device == InputDevice::None ? CloneInput{} :
                read_device_input(device, padStates, padConnected, winmmPads, prevJump, prevVehToggle, prevWeaponCycle, prevInteract);
            if (appearanceRequest && device == InputDevice::Keyboard) {
                in.aim = false;
                in.fire = false;
            }
            if (weaponWheelEnabled && c.slotId == 0) {
                const bool ready = i == 0 && hostRouting && secondView.running && secondView.shown.ok &&
                    !muteForMenu && !menu.IsOpen() && !g_demoTarget && !appearanceRequest &&
                    device != InputDevice::None && device != InputDevice::Keyboard && device != primaryPad &&
                    is_device_available(device, padConnected, winmmPads) &&
                    !inVeh && !valid(c.targetVeh) &&
                    screenFadedIn && !protDeadOrBusted && !manualBring && !autoRespawnBring;
                const bool canOpen = ready && !in.vehTogglePressed;
                if (c.trunkOpen) {
                    update_trunk(c, in, cpos, ready, realAmmo);
                } else if (canOpen) {
                    const auto choice = update_weapon_wheel(c, in, device, tNow, bags[c.slotId]);
                    if (choice.made && choice.weapon == kFirstAidItem) use_first_aid(c);
                    else if (choice.made) equip_from_bag(c, choice.weapon);
                } else {
                    if (c.weaponWheel.pressedAt) in.weaponCyclePressed = false;
                    c.weaponWheel = {};
                }
            }
            Ref combatVehicle{};
            if (driverCombatEnabled && inVeh && !muteForMenu && !menu.IsOpen() && !appearanceRequest &&
                !g_demoTarget && !legacyDemo && !in.vehTogglePressed && screenFadedIn && hasGetVehUsing &&
                hasGetSeat && (hasAmmoStock || rules.unlimitedAmmo) && hasShapeTest &&
                is_device_available(device, padConnected, winmmPads)) {
                const Ref current = A::GET_VEHICLE_PED_IS_USING(c.actor, false);
                if (dispatched() && valid(current)) {
                    const Ref wheel = A::GET_PED_IN_VEHICLE_SEAT(current, -1);
                    if (dispatched() && same(wheel, c.actor)) combatVehicle = current;
                }
            }
            const auto driverCombat = read_driver_combat(in, device == InputDevice::Keyboard, valid(combatVehicle));
            if (c.driverAiming && !driverCombat.aim) {
                c.wasAiming = false;
                c.lastAimLock = {};
                c.shotTarget = {};
            }
            const bool driverAimStarts = driverCombat.aim && !c.driverAiming;
            c.driverAiming = driverCombat.aim;
            // TwinPort second view: the first clone moves and aims relative to its
            // player's own camera. These shadow the shared basis for this clone only.
            float ownFx = camFx, ownFy = camFy, ownRx = camRx, ownRy = camRy;
            const bool ownView = secondView.on() && i == 0 && secondView.running && secondView.shown.ok;
            const auto open_window = [&](Ref vehicle, int seat) {
                if (hasRemoveVehicleWindow && valid(vehicle) && seat >= kDriverSeat && seat <= 2)
                    A::REMOVE_VEHICLE_WINDOW(vehicle, seat + 1);
            };
            NativeAimFlags ownAim = aimFlags;
            if (secondView.on() && i == 0) {
                secondView.take_input(in.aimRight, in.aimUp, valid(combatVehicle) ? driverCombat.aim : in.aim,
                                      in.lookBehindHeld);
                secondView.basis(ownFx, ownFy, ownRx, ownRy);
                ownAim.forward = false;  // a fresh aim starts where this player's camera looks, not along the body
            }
            const float camFx = ownFx, camFy = ownFy, camRx = ownRx, camRy = ownRy;
            const NativeAimFlags aimFlags = ownAim;
            {
                const bool input = std::hypot(in.moveFwd, in.moveRight) > 0.08f || in.aim || in.fire || in.jumpPressed || in.vehTogglePressed;
                const bool busy = inVeh || valid(c.targetVeh) || c.jacking || tNow < c.meleeUntilMs + 300 ||
                    tNow < interactUntilMs + 500 || reloadHoldsBody || tNow < c.assignedVehUntilMs || tNow < c.leavePendingUntilMs ||
                    (c.lastJumpMs && tNow - c.lastJumpMs < 2600) || c.underCloseAttack || storySwap ||
                    (hasInAir && A::IS_ENTITY_IN_AIR(c.actor)) || (hasIsRagdoll && A::IS_PED_RAGDOLL(c.actor)) ||
                    (hasFalling && A::IS_PED_FALLING(c.actor));
                const bool walks = std::hypot(in.moveFwd, in.moveRight) > 0.3f && !in.aim && !in.fire;
                guard_body(c, cpos, input, busy, walks ? camFx * in.moveFwd + camRx * in.moveRight : 0.0f,
                           walks ? camFy * in.moveFwd + camRy * in.moveRight : 0.0f);
            }
            // Beside player 1: narrower, and neither pushes the other away.
            if (!inVeh && !playerInVeh && finite(ppos) && finite(cpos) && valid(player) && dist_sq(cpos, ppos) < 1.6f * 1.6f) {
                if (has("SET_PED_CAPSULE")) A::SET_PED_CAPSULE(c.actor, 0.2f, false);
                if (dist_sq(cpos, ppos) < 1.1f * 1.1f && has("SET_ENTITY_NO_COLLISION_ENTITY")) {
                    A::SET_ENTITY_NO_COLLISION_ENTITY(c.actor, player, true);
                    A::SET_ENTITY_NO_COLLISION_ENTITY(player, c.actor, true);
                }
            }
            // D-pad left beside player 1: hand in hand, until one of them walks off.
            if (i == 0 && has("SET_IK_TARGET") && hasForward) {
                tryHands.poll(tNow);
                const bool pressed = (in.pad & 0x0004) && !(c.padBefore & 0x0004) && !c.trunkOpen;
                const float apart = finite(ppos) && finite(cpos) ? std::sqrt(dist_sq(cpos, ppos)) : 99.0f;
                const bool can = !inVeh && !playerInVeh && !storyScene && !p1Down.down && !in.aim && !in.fire && tryHands.allowed();
                if (pressed && c.holdingHands) c.holdingHands = false;
                else if (pressed && can && apart < 1.6f) c.holdingHands = true, tryHands.begin(tNow);
                else if (pressed && can) notify(c, tr("hands.closer", "Stand beside player 1 to hold hands"));
                if (!can || apart > 1.9f) c.holdingHands = false;
                if (c.holdingHands) {
                    const Vec3 mid{(cpos.x + ppos.x) * 0.5f, (cpos.y + ppos.y) * 0.5f, std::min(cpos.z, ppos.z) - 0.08f};
                    const auto reach = [&](Ref ped, Vec3 from) {
                        const Vec3 f = A::GET_ENTITY_FORWARD_VECTOR(ped);
                        if (!finite(f)) return;
                        const Vec3 to{mid.x - from.x, mid.y - from.y, mid.z - from.z};
                        const float right = to.x * f.y - to.y * f.x, ahead = to.x * f.x + to.y * f.y;
                        // 3 the left arm, 4 the right one; the point is given from the body, by its own axes.
                        A::SET_IK_TARGET(ped, right < 0 ? 3 : 4, ped, -1, Vec3{right, ahead, to.z}, 0, 250, 350);
                    };
                    reach(c.actor, cpos);
                    reach(player, ppos);
                }
            }
            c.padBefore = in.pad;
            // Never let native AI start autonomous combat or fleeing on a clone when its player isn't aiming/firing
            if (!inVeh && tNow >= c.meleeUntilMs && !in.aim && !in.fire && !valid(c.targetVeh) &&
                ((hasInCombat && A::IS_PED_IN_COMBAT(c.actor, Ref{})) ||
                 (c.usesNpcAppearance && hasFleeing && A::IS_PED_FLEEING(c.actor)))) {
                // Not at every tick: a protagonist the game keeps "in combat" would never take a step.
                if (tNow - c.lastCalmMs >= 1500) {
                    c.lastCalmMs = tNow;
                    clear_npc_behavior(c.actor);
                    if (hasStand && !c.wasMoving) A::TASK_STAND_STILL(c.actor, -1);
                    c.wasMoving = false;
                    c.wasAiming = false;
                }
            }

            // Detect close-range animal / melee attack or ragdoll so the clone can break free with Square/X/B/E
            c.underCloseAttack = false;
            if (!inVeh && finite(cpos)) {
                const bool cloneRagdoll = hasIsRagdoll && A::IS_PED_RAGDOLL(c.actor);
                const bool cloneInMelee = hasInMelee && A::IS_PED_IN_MELEE_COMBAT(c.actor);
                Ref closeAttacker{};
                if (cloneRagdoll || cloneInMelee || in.jumpPressed || in.interactPressed) {
                    closeAttacker = find_combat_target(c.actor, cpos, camFx, camFy, 2.4f, player, clones, hasIsDead);
                }
                // Only an animal or a ped fighting this clone counts: B next to a shopkeeper or a passer-by
                // must stay an interaction, never a shove with damage.
                const bool attackerHostile = valid(closeAttacker) &&
                    ((hasHumanPed && !A::IS_PED_HUMAN(closeAttacker)) ||
                     (hasInCombat && A::IS_PED_IN_COMBAT(closeAttacker, c.actor)));
                if (!attackerHostile) closeAttacker = {};
                c.underCloseAttack = cloneRagdoll || cloneInMelee || attackerHostile;
                const bool breakFreeRequested = c.underCloseAttack && (in.jumpPressed || (in.interactPressed && tNow >= c.meleeUntilMs + 400));
                if (breakFreeRequested && (tNow - c.lastBreakFreeMs >= 450)) {
                    c.lastBreakFreeMs = tNow;
                    if (hasClearTaskImm && !cloneRagdoll) A::CLEAR_PED_TASKS_IMMEDIATELY(c.actor, true, true);
                    else if (hasClearTask) A::CLEAR_PED_TASKS(c.actor, true, true);
                    if (valid(closeAttacker) && A::DOES_ENTITY_EXIST(closeAttacker)) {
                        const Vec3 ap = A::GET_ENTITY_COORDS(closeAttacker, true);
                        if (finite(ap)) {
                            float dx = ap.x - cpos.x, dy = ap.y - cpos.y;
                            float len = std::max(0.1f, std::hypot(dx, dy));
                            if (hasApplyForce) {
                                A::APPLY_FORCE_TO_ENTITY_CENTER_OF_MASS(
                                    closeAttacker, 1, Vec3{(dx / len) * 7.5f, (dy / len) * 7.5f, 2.5f},
                                    false, false, true, false);
                            }
                            if (hasApplyDmg) {
                                A::APPLY_DAMAGE_TO_PED(closeAttacker, 25, 0, c.actor, false, joaat("WEAPON_UNARMED"));
                            }
                        }
                    }
                    c.wasMoving = false;
                    c.wasAiming = false;
                    char msg[96];
                    std::snprintf(msg, sizeof(msg), "Clone %zu broke free!", c.slotId + 1);
                    set_status(msg);
                    continue;
                }
                // Manual interact button (B / Circle / E): force immediate ground pickup scan nearby
                if (in.weaponCyclePressed && !in.aim && clonePickupsEnabled && take_nearby(c, cpos, realAmmo, sharePickupsEnabled, ppos, true))
                    in.weaponCyclePressed = false;
                if (in.vehTogglePressed && clonePickupsEnabled && !valid(c.targetVeh) && take_nearby(c, cpos, realAmmo, sharePickupsEnabled, ppos, false))
                    in.vehTogglePressed = false;
                // B: a blow at whoever is in front.
                if (in.interactPressed && strike(c, cpos, camFx, camFy, player)) in.interactPressed = false;
            }

            if (!inVeh && valid(c.targetVeh)) {
                const Ref vehicle = c.targetVeh;
                const bool exists = A::DOES_ENTITY_EXIST(vehicle);
                // A driver of the city's is there to be pulled out; a teammate never.
                const Ref sitting = exists && c.jacking ? A::GET_PED_IN_VEHICLE_SEAT(vehicle, c.targetSeat) : Ref{};
                const bool ally = valid(sitting) && (same(sitting, player) || is_already_tracked(sitting));
                const bool conflict = exists && (c.jacking ? ally : (seat_occupied(vehicle, c.targetSeat, c.actor) ||
                    (hasIsJacking && A::IS_PED_JACKING(c.actor))));
                const bool cancel = in.vehTogglePressed || in.jumpPressed || in.aim;
                if (exists && !conflict && !cancel && tNow < c.targetVehUntilMs) continue;

                const int intendedSeat = c.targetSeat;
                c.jacking = false;
                const bool stuckAsPassenger = exists && !conflict && !cancel && intendedSeat >= 0;
                cancel_vehicle_entry(c.actor);
                clear_clone_veh_target(c);
                if (stuckAsPassenger && finite(cpos) &&
                    dist_sq(cpos, A::GET_ENTITY_COORDS(vehicle, true)) <= kPassengerEntryRadius * kPassengerEntryRadius) {
                    // clear_clone_veh_target above releases the reservation and resets targetSeat.
                    if (seat_free(vehicle, intendedSeat, hasSeatFree) &&
                        !seat_reserved(vehicle, intendedSeat, playerApproach, clones, c.actor, tNow)) {
                        A::SET_PED_INTO_VEHICLE(c.actor, vehicle, intendedSeat);
                    }
#ifdef TWINPORT_TEST_HOOKS
                    api->log("story_probe: test veh walk-in timed out, seated directly");
#endif
                    continue;
                }
                if (conflict && !cancel) {
                    const auto seat = free_passenger_seat(vehicle, hasSeatFree, playerApproach, clones, c.actor, tNow);
                    if (seat && finite(cpos) &&
                        dist_sq(cpos, A::GET_ENTITY_COORDS(vehicle, true)) <= kPassengerEntryRadius * kPassengerEntryRadius) {
                        A::SET_PED_INTO_VEHICLE(c.actor, vehicle, *seat);
                    }
                    continue;
                }
                if (in.vehTogglePressed) continue;
            }

            // Anti-jacking symmetry: if this clone is ever trying to jack the protagonist or another clone,
            // cancel immediately and seat the clone in a free passenger seat instead.
            if (!inVeh && hasIsJacking && A::IS_PED_JACKING(c.actor)) {
                const Ref victim = hasGetJackTarget ? A::GET_JACK_TARGET(c.actor) : Ref{};
                const bool victimIsAlly = valid(victim) && (same(victim, player) || is_already_tracked(victim));
                if (victimIsAlly) {
                    const Ref victimCar = hasGetVehUsing ? A::GET_VEHICLE_PED_IS_USING(victim, false) : Ref{};
                    cancel_vehicle_entry(c.actor);
                    clear_clone_veh_target(c);
                    if (valid(victimCar) && A::DOES_ENTITY_EXIST(victimCar)) {
                        const auto seat = free_passenger_seat(victimCar, hasSeatFree, playerApproach, clones, c.actor, tNow);
                        if (seat) {
                            A::SET_PED_INTO_VEHICLE(c.actor, victimCar, *seat);
                            if (dispatched()) {
                                c.assignedVeh = victimCar;
                                c.assignedSeat = *seat;
                                c.assignedVehUntilMs = tNow + 1800;
                                c.retryAssignedSeatAtMs = tNow + 200;
                                lock_clone_ai(c.actor, player, c.usesNpcAppearance);
                            }
                        }
                    }
                    continue;
                }
            }

            // Retain disguised NPC clones if ambient AI tries to eject them right after boarding an ally vehicle
            if (!inVeh && (in.vehTogglePressed || in.jumpPressed || in.aim)) c.retryAssignedSeatAtMs = 0;
            if (!inVeh && take_assigned_seat_retry(c, tNow)) {
                if (A::DOES_ENTITY_EXIST(c.assignedVeh) && finite(cpos) &&
                    dist_sq(cpos, A::GET_ENTITY_COORDS(c.assignedVeh, true)) <= kPassengerEntryRadius * kPassengerEntryRadius) {
                    int targetSeat = c.assignedSeat;
                    if (targetSeat < kDriverSeat || !seat_free(c.assignedVeh, targetSeat, hasSeatFree) ||
                        seat_reserved(c.assignedVeh, targetSeat, playerApproach, clones, c.actor, tNow)) {
                        const auto fallback = free_passenger_seat(c.assignedVeh, hasSeatFree, playerApproach, clones, c.actor, tNow);
                        targetSeat = fallback ? *fallback : -2;
                    }
                    if (targetSeat >= kDriverSeat) {
                        cancel_vehicle_entry(c.actor);
                        A::SET_PED_INTO_VEHICLE(c.actor, c.assignedVeh, targetSeat);
                        if (dispatched()) lock_clone_ai(c.actor, player, true);
                        continue;
                    }
                }
            }

            if (in.vehTogglePressed && tNow - c.lastVehToggleMs >= 300) {
                c.lastVehToggleMs = tNow;
                if (inVeh && hasGetVehUsing && hasLeaveVeh) {
                    const Ref vehicle = A::GET_VEHICLE_PED_IS_USING(c.actor, false);
                    if (valid(vehicle) && A::DOES_ENTITY_EXIST(vehicle)) {
                        A::TASK_LEAVE_VEHICLE(c.actor, vehicle, 0, Ref{}, 0, 0);
                        c.leavePendingUntilMs = tNow + 2000;
                        c.assignedVeh = {};
                        c.assignedSeat = -2;
                        c.assignedVehUntilMs = 0;
                        c.retryAssignedSeatAtMs = 0;
                        continue;
                    }
                } else if (!inVeh && canBoardAsPassenger && finite(cpos)) {
                    Ref vehicle = find_nearest_vehicle(cpos, kPassengerEntryRadius);
                    // 4PlayersCoop v2.0.2 (vyksav), adapted for TwinPort on 2026-12-18.
                    bool preferPassenger = false;
                    bool reclaimWheel = false;
                    if (valid(playerVehicle) && A::DOES_ENTITY_EXIST(playerVehicle)) {
                        const Vec3 sharedPos = A::GET_ENTITY_COORDS(playerVehicle, true);
                        const Vec3 otherPos = valid(vehicle) && !same(vehicle, playerVehicle)
                            ? A::GET_ENTITY_COORDS(vehicle, true) : sharedPos;
                        const bool otherClose = valid(vehicle) && !same(vehicle, playerVehicle) &&
                            finite(otherPos) && dist_sq(cpos, otherPos) <= 3.0f * 3.0f;
                        if (!otherClose && finite(sharedPos) && dist_sq(cpos, sharedPos) <= 10.0f * 10.0f) {
                            reclaimWheel = can_reclaim_guarded_wheel(playerVehicle, c.actor, exclusiveVehicle,
                                                                   exclusiveDriver, playerApproach, clones, tNow);
                            if (reclaimWheel ||
                                free_passenger_seat(playerVehicle, hasSeatFree, playerApproach, clones, c.actor, tNow)) {
                                vehicle = playerVehicle;
                                preferPassenger = true;
                            }
                        }
                    }
#ifdef TWINPORT_TEST_HOOKS
                    if (!valid(vehicle)) api->log("story_probe: test veh no vehicle within reach");
#endif
                    if (valid(vehicle)) {
                        // Never allow a clone to claim the driver seat if the protagonist or another clone is already
                        // driving or boarding this vehicle.
                        bool allyHasWheel = (playerInVeh && same(playerVehicle, vehicle) &&
                                             same(A::GET_PED_IN_VEHICLE_SEAT(vehicle, kDriverSeat), player));
                        if (!allyHasWheel) {
                            for (std::size_t oi = 0; oi < clones.size(); ++oi) {
                                if (oi == i) continue;
                                if (cloneInVehList[oi] && hasGetVehUsing &&
                                    same(A::GET_VEHICLE_PED_IS_USING(clones[oi].actor, false), vehicle) &&
                                    same(A::GET_PED_IN_VEHICLE_SEAT(vehicle, kDriverSeat), clones[oi].actor)) {
                                    allyHasWheel = true;
                                    break;
                                }
                            }
                        }
                        // An occupied wheel wins over the earlier vacancy observation.
                        reclaimWheel = !allyHasWheel && reclaimWheel &&
                            can_reclaim_guarded_wheel(vehicle, c.actor, exclusiveVehicle, exclusiveDriver,
                                                      playerApproach, clones, tNow);
                        // The city's drivers are pulled out, as player 1 does.
                        const Ref driver = !allyHasWheel && !preferPassenger && !reclaimWheel && hasGetSeat
                            ? A::GET_PED_IN_VEHICLE_SEAT(vehicle, kDriverSeat) : Ref{};
                        const bool jack = valid(driver) && hasEnterVeh && !c.usesNpcAppearance && !same(driver, player) &&
                            !is_already_tracked(driver) && !(same(playerVehicle, vehicle) && valid(player));
                        const auto seat = reclaimWheel || jack ? std::optional<int>{kDriverSeat} :
                            (allyHasWheel || preferPassenger)
                                ? free_passenger_seat(vehicle, hasSeatFree, playerApproach, clones, c.actor, tNow)
                                : choose_vehicle_seat(vehicle, hasSeatFree, playerApproach, clones, c.actor, tNow);
                        if (!seat) {
                            set_status("No free passenger seats");
                            continue;
                        }
                        A::CLEAR_PED_TASKS(c.actor, true, true);
                        c.wasMoving = false;
                        c.wasAiming = false;
                        c.lastTaskHdgRad = -10.0f;
                        if (*seat == kDriverSeat && !same(playerVehicle, vehicle) && canLockDoors &&
                            hasVehicleSpeed && A::GET_ENTITY_SPEED(vehicle) < 0.5f &&
                            std::none_of(protectedDrivers.begin(), protectedDrivers.end(),
                                [&](const ProtectedDriver& guard) { return same(guard.vehicle, vehicle); })) {
                            const int lock = A::GET_VEHICLE_DOOR_LOCK_STATUS(vehicle);
                            if (lock == 2 || lock == 7) {
                                const int count = A::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(vehicle);
                                bool empty = count >= 0 && count <= 16;
                                for (int s = kDriverSeat; empty && s < count; ++s) {
                                    empty = !seat_occupied(vehicle, s) &&
                                        !seat_reserved(vehicle, s, playerApproach, clones, c.actor, tNow);
                                }
                                if (empty) {
                                    A::SET_VEHICLE_DOORS_LOCKED(vehicle, 1);
                                    if (hasRemoveVehicleWindow) A::REMOVE_VEHICLE_WINDOW(vehicle, 0);
                                }
                            }
                        }
                        // Players walk to their door and get in like player 1, driver or passenger. Disguised NPC
                        // clones are seated directly, so ambient AI never yanks them out or loops the entry.
                        if (reclaimWheel || c.usesNpcAppearance || !hasEnterVeh) {
                            A::SET_PED_INTO_VEHICLE(c.actor, vehicle, *seat);
                            if (dispatched()) {
                                c.assignedVeh = vehicle;
                                c.assignedSeat = *seat;
                                c.assignedVehUntilMs = tNow + 1800;
                                c.retryAssignedSeatAtMs = tNow + 200;
                                lock_clone_ai(c.actor, player, c.usesNpcAppearance);
                            }
                        } else {
                            c.targetVeh = vehicle;
                            c.targetSeat = *seat;
                            const int entryMs = *seat == kDriverSeat ? kVehicleEntryTimeoutMs : 5000;
                            c.jacking = jack;
                            c.targetVehUntilMs = tNow + entryMs;
                            A::TASK_ENTER_VEHICLE(c.actor, vehicle, entryMs, *seat, 2.0f, jack ? 1 | 8 : 1);  // 8: whoever sits there is pulled out
#ifdef TWINPORT_TEST_HOOKS
                            {
                                char vb[160];
                                std::snprintf(vb, sizeof(vb), "story_probe: test veh P%zu walks to seat %d", i + 2, *seat);
                                api->log(vb);
                            }
#endif
                        }
                        continue;
                    }
                }
            }

            // --- Vehicle control (clone drives whenever in seat -1) ---
            if (inVeh) {
                if (tNow < c.leavePendingUntilMs) continue;
                if (tNow - c.enteredVehAtMs >= 600) {
                    const Ref veh = hasGetVehUsing ? A::GET_VEHICLE_PED_IS_USING(c.actor, false) : Ref{};
                    const bool cloneIsDriver = valid(veh) && hasGetSeat &&
                        same(A::GET_PED_IN_VEHICLE_SEAT(veh, kDriverSeat), c.actor);
                    if (cloneIsDriver) {
                        if (valid(c.passengerAimVehicle)) {
                            c.passengerAimVehicle = {};
                            c.passengerAimSeat = -2;
                            c.wasAiming = false;
                        }
                        // 4PlayersCoop v2.0.1 (vyksav), adapted for TwinPort on 2026-12-18.
                        if (!same(c.lastDrivenVehicle, veh)) {
                            c.lastDrivenVehicle = veh;
                            c.lastDriveAction = -1;
                            c.lastVehPosMs = 0;
                            c.lastForwardSpeed.reset();
                            c.currentSteerBias = 0.0f;
                        }
                        if (hasForward) {
                            const Vec3 position = A::GET_ENTITY_COORDS(veh, true);
                            const bool havePosition = dispatched();
                            const Vec3 forward = A::GET_ENTITY_FORWARD_VECTOR(veh);
                            if (havePosition && dispatched()) observe_driver_speed(c, position, forward, tNow);
                            else {
                                c.lastVehPosMs = 0;
                                c.lastForwardSpeed.reset();
                            }
                        }
                        auto forwardSpeed = c.lastForwardSpeed;
                        if (!forwardSpeed && hasVehicleSpeed) {
                            const float speed = A::GET_ENTITY_SPEED(veh);
                            if (dispatched() && std::isfinite(speed) &&
                                (!hasForward || speed > 1.5f)) forwardSpeed = speed;
                        }

                        int action = 1;  // coasting / keep the ambient driver AI from taking over
                        if (driverCombat.handbrake) {
                            action = 6;
                        } else if (in.throttle > 0.15f) {
                            if (!hasSteerBias && in.steerLeft) action = 7;
                            else if (!hasSteerBias && in.steerRight) action = 8;
                            else action = (in.boost || in.throttle > 0.65f) ? 34 : 9;
                        } else if (in.brake > 0.15f && forwardSpeed.value_or(2.0f) > 1.5f) {
                            action = 24;
                        } else if (in.brake > 0.15f) {
                            action = hasSteerBias ? 28 : (in.steerLeft ? 13 : (in.steerRight ? 14 : 28));
                        } else if (!hasSteerBias && in.steerLeft) {
                            action = 4;
                        } else if (!hasSteerBias && in.steerRight) {
                            action = 5;
                        }

                        const bool resetSteer = hasVehTempAction && released_throttle(c.lastDriveAction, action);
                        if (hasVehTempAction && refresh_driver_task(c.lastDriveAction, action, c.lastVehActionMs, tNow)) {
                            A::TASK_VEHICLE_TEMP_ACTION(c.actor, veh, action, kDriveTaskDurationMs);
                            if (dispatched()) {
                                c.lastDriveAction = action;
                                c.lastVehActionMs = tNow;
                            }
                        }
                        if (hasSteerBias) {
                            const float magnitude = clampf(std::fabs(in.steer), 0.0f, 1.0f);
                            const float speedScale = 1.0f / (1.0f + 0.11f *
                                std::max(0.0f, std::fabs(forwardSpeed.value_or(0.0f)) - 5.0f));
                            const float curve = magnitude * (0.45f + 0.55f * magnitude);
                            const float targetBias = magnitude <= 0.02f ? 0.0f
                                : -std::copysign(0.68f * curve * speedScale, in.steer);
                            c.currentSteerBias = step_vehicle_steer(c.currentSteerBias, targetBias, dt, resetSteer);
                            A::SET_VEHICLE_STEER_BIAS(veh, c.currentSteerBias);
                        }
                        if (driverCombat.aim && same(combatVehicle, veh)) {
                            // As for a passenger: aiming with empty hands draws a gun.
                            const bool drawGun = driverAimStarts &&
                                !is_firearm_weapon(clone_effective_weapon(c, hasGetCurWpn, hasHeldWpn));
                            if ((driverCombat.cycle || drawGun) && c.armed) {
                                cycle_clone_weapon(c, c.slotId + 1, hasGiveWpnCol, hasHasWeapon, hasSetWeapon,
                                                   hasGetCurWpn, hasBestWpn, hasHeldWpn);
                            }
                            const auto w = clone_effective_weapon(c, hasGetCurWpn, hasHeldWpn);
                            if (is_firearm_weapon(w) && finite(cpos) && hasHasWeapon) {
                                const bool owned = A::HAS_PED_GOT_WEAPON(c.actor, w, 0, false);
                                if (dispatched() && owned && A::IS_WEAPON_A_GUN(w) && dispatched()) {
                                    const bool freshAim = !c.wasAiming;
                                    c.wasAiming = true;
                                    update_free_aim(c, freshAim, in, cpos, camFx, camFy, camRx, camRy, dt, tNow,
                                                    rules.aimMode, player, clones, veh, 1.2f, aimFlags,
                                                    ownView ? &secondView.shown : nullptr);
                                    if (freshAim) open_window(veh, kDriverSeat);
                                    if (driverCombat.fire && !driverCombat.cycle && !c.shotBlocked) {
                                        fire_clone_weapon(c, w, c.aimHit, tNow, hasWpnGroup, hasMaxClip, hasReload,
                                                          hasWpnEnt, hasShootIgnore, hasShootBullet, realAmmo,
                                                          player, clones, aimFlags.shapeTest, veh);
                                    }
                                } else {
                                    c.wasAiming = false;
                                    c.shotTarget = {};
                                }
                            } else {
                                c.wasAiming = false;
                                c.shotTarget = {};
                            }
                        }
                    } else {
                        c.lastDrivenVehicle = {};
                        // Passenger drive-by: cycle weapon, aim and shoot from the window
                        if (in.reloadPressed || in.interactPressed) {
                            reload_clone(c, clone_effective_weapon(c, hasGetCurWpn, hasHeldWpn), tNow, hasMakeReload, hasMaxClip, realAmmo);
                        }
                        if (in.weaponCyclePressed) {
                            cycle_clone_weapon(c, c.slotId + 1, hasGiveWpnCol, hasHasWeapon, hasSetWeapon, hasGetCurWpn,
                                               hasBestWpn, hasHeldWpn);
                        }
                        if ((in.aim || in.fire) && finite(cpos)) {
                            const bool freshAim = !c.wasAiming;
                            c.wasAiming = true;
                            std::uint32_t w = clone_effective_weapon(c, hasGetCurWpn, hasHeldWpn);
                            if (!is_firearm_weapon(w) && freshAim) {
                                cycle_clone_weapon(c, c.slotId + 1, hasGiveWpnCol, hasHasWeapon, hasSetWeapon, hasGetCurWpn,
                                                   hasBestWpn, hasHeldWpn);
                                w = clone_effective_weapon(c, hasGetCurWpn, hasHeldWpn);
                            }
                            if (is_firearm_weapon(w)) {
                                const Vec3 aimPos = update_free_aim(c, freshAim, in, cpos, camFx, camFy, camRx, camRy, dt,
                                                                    tNow, rules.aimMode, player, clones,
                                                                    valid(veh) ? veh : c.actor, 1.2f, aimFlags,
                                                                    ownView ? &secondView.shown : nullptr);
                                if (freshAim && valid(veh)) open_window(veh, passenger_aim_seat(veh, c.actor, 4));
                                const bool aimMoved = tNow - c.lastAimTaskMs >= 220 &&
                                    (std::fabs(aimPos.x - c.lastAimTarget.x) + std::fabs(aimPos.y - c.lastAimTarget.y) + std::fabs(aimPos.z - c.lastAimTarget.z)) > 1.0f;
                                if (hasVehAimCoord && (freshAim || aimMoved || (tNow - c.lastAimTaskMs >= 1200))) {
                                    A::TASK_VEHICLE_AIM_AT_COORD(c.actor, aimPos);
                                    c.lastAimTaskMs = tNow;
                                    c.lastAimTarget = aimPos;
                                    if (dispatched()) {
                                        c.passengerAimVehicle = {};
                                        c.passengerAimSeat = -2;
                                        if (valid(veh) && hasGetSeat && hasMaxPass) {
                                            const int count = A::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(veh);
                                            if (dispatched() && count > 0 && count <= 16) {
                                                c.passengerAimSeat = passenger_aim_seat(veh, c.actor, count);
                                                if (c.passengerAimSeat >= 0) c.passengerAimVehicle = veh;
                                            }
                                        }
                                    }
                                }
                                if (in.fire && !c.shotBlocked) {
                                    fire_clone_weapon(c, w, c.aimHit, tNow, hasWpnGroup, hasMaxClip, hasReload, hasWpnEnt, hasShootIgnore, hasShootBullet, realAmmo,
                                      player, clones, aimFlags.shapeTest, veh);
                                }
                            }
                        } else if (c.wasAiming) {
                            c.wasAiming = false;
                            c.keptLock = c.lastAimLock;
                            c.keptMs = tNow;
                            c.lastAimLock = {};
                            c.shotTarget = {};
                            if (take_passenger_aim_cleanup(c, veh) && hasClearTask) {
                                A::CLEAR_PED_TASKS(c.actor, false, false);
                            }
                        }
                    }
                }
                continue;
            }

            if (in.weaponCyclePressed && !toggle_holster(c)) {
                cycle_clone_weapon(c, c.slotId + 1, hasGiveWpnCol, hasHasWeapon, hasSetWeapon, hasGetCurWpn,
                                   hasBestWpn, hasHeldWpn);
            }
            if (reloadHoldsBody) continue;
            // A blow is let through; walking off ends it.
            if (tNow < c.meleeUntilMs) {
                if (std::hypot(in.moveFwd, in.moveRight) < 0.6f || tNow + 500 < c.meleeUntilMs) continue;
                c.meleeUntilMs = tNow;
                clear_npc_behavior(c.actor);
            }
            if (in.reloadPressed) {
                reload_clone(c, clone_effective_weapon(c, hasGetCurWpn, hasHeldWpn), tNow, hasMakeReload, hasMaxClip, realAmmo);
            }

            // --- Aiming, strafing and firing on foot (always-on clone auto-aim) ---
            if ((in.aim || in.fire) && finite(cpos)) {
                clear_clone_veh_target(c);
                const bool freshAim = !c.wasAiming;
                c.wasAiming = true;
                c.wasMoving = false;
                if (hasMoveRate) A::SET_PED_MOVE_RATE_OVERRIDE(c.actor, 1.0f);

                const Vec3 aimPos = update_free_aim(c, freshAim, in, cpos, camFx, camFy, camRx, camRy, dt, tNow,
                                                    rules.aimMode, player, clones, c.actor, 0.5f, aimFlags,
                                                    ownView ? &secondView.shown : nullptr);
                // As in a vehicle: aiming with empty hands draws a gun.
                if (in.aim && !c.drewToAim && !is_firearm_weapon(clone_effective_weapon(c, hasGetCurWpn, hasHeldWpn))) {
                    if (!toggle_holster(c))
                        cycle_clone_weapon(c, c.slotId + 1, hasGiveWpnCol, hasHasWeapon, hasSetWeapon, hasGetCurWpn,
                                           hasBestWpn, hasHeldWpn);
                }
                if (in.aim != c.drewToAim) {
                    c.drewToAim = in.aim;
                    const std::uint32_t held = clone_effective_weapon(c, hasGetCurWpn, hasHeldWpn);
                    const std::uint32_t type = hasAmmoStock && held ? A::GET_PED_AMMO_TYPE_FROM_WEAPON(c.actor, held) : 0;
                    char line[160];
                    std::snprintf(line, sizeof(line), "story_probe: P%zu aim=%d fire=%d own view=%d weapon=%08X ammo=%d real=%d",
                                  c.slotId + 2, in.aim ? 1 : 0, in.fire ? 1 : 0, ownView ? 1 : 0, held,
                                  type ? A::GET_PED_AMMO_BY_TYPE(c.actor, type) : -1, realAmmo ? 1 : 0);
                    api->log(line);
                }
#ifdef TWINPORT_TEST_HOOKS
                if (c.lockEvent) {
                    char ev[200];
                    const Vec3 lp = valid(c.lastAimLock) ? A::GET_ENTITY_COORDS(c.lastAimLock, true) : Vec3{};
                    std::snprintf(ev, sizeof(ev), "story_probe: test lock P%zu %s mode=%s at=(%.1f %.1f %.1f) health=%d",
                                  c.slotId + 2, c.lockEvent, coop_aim::kModeKeys[static_cast<int>(rules.aimMode)],
                                  lp.x, lp.y, lp.z, valid(c.lastAimLock) ? A::GET_ENTITY_HEALTH(c.lastAimLock) : -1);
                    api->log(ev);
                }
                if (freshAim || tNow - c.lastShotMs < 20 || tNow % 1000 < 20) {
                    char line[256];
                    std::snprintf(line, sizeof(line),
                                  "story_probe: test aim P%zu yaw=%.2f pitch=%.2f blend=%.2f lock=%d shot=%d blocked=%d hit=(%.1f %.1f %.1f) from=(%.1f %.1f %.1f) cam=(%.2f %.2f)",
                                  c.slotId + 2, c.aim.yaw, c.assistAim.pitch, c.aimBlend, valid(c.lastAimLock) ? 1 : 0,
                                  valid(c.shotTarget) ? 1 : 0, c.shotBlocked ? 1 : 0,
                                  c.aimHit.x, c.aimHit.y, c.aimHit.z, cpos.x, cpos.y, cpos.z, camFx, camFy);
                    api->log(line);
                    if (valid(testFoe) && A::DOES_ENTITY_EXIST(testFoe)) {
                        const Vec3 fp = A::GET_ENTITY_COORDS(testFoe, true);
                        const coop_aim::State t = coop_aim::toward(cpos.x, cpos.y, cpos.z + 0.6f, fp.x, fp.y, fp.z);
                        std::snprintf(line, sizeof(line),
                                      "story_probe: test foe gap=%.2f dist=%.1f hostile=%d combat=%d rel=%u dead=%d",
                                      coop_aim::wrap(t.yaw - c.aim.yaw), std::hypot(fp.x - cpos.x, fp.y - cpos.y),
                                      is_hostile_to_team(testFoe, player, clones, aimFlags) ? 1 : 0,
                                      aimFlags.inCombat && A::IS_PED_IN_COMBAT(testFoe, player) ? 1 : 0,
                                      aimFlags.relation ? static_cast<unsigned>(A::GET_RELATIONSHIP_BETWEEN_PEDS(testFoe, player)) : 99u,
                                      A::IS_ENTITY_DEAD(testFoe) ? 1 : 0);
                        api->log(line);
                    }
                }
#endif

                std::uint32_t w = clone_effective_weapon(c, hasGetCurWpn, hasHeldWpn);
                const bool armedNow = is_firearm_weapon(w);

                if (!armedNow) {
                    // Unarmed: hit whoever stands closest, like player 1's melee
                    if (in.fire && tNow + 500 >= c.meleeUntilMs) {
                        float adx = 0.0f, ady = 0.0f, adz = 0.0f;
                        coop_aim::direction(c.aim, adx, ady, adz);
                        strike(c, cpos, adx, ady, player);
                    }
                    continue;
                }

                {
                    // Turned at once only when the aim begins far from the body: set at every tick, the heading
                    // fights the aim task's own turn and the whole body trembles.
                    const float aimHdg = wrap_rad(std::atan2(-(aimPos.x - cpos.x), aimPos.y - cpos.y));
                    const Vec3 body = hasForward ? A::GET_ENTITY_FORWARD_VECTOR(c.actor) : Vec3{};
                    const float gap = finite(body) && std::hypot(body.x, body.y) > 0.01f
                        ? angle_diff_rad(aimHdg, wrap_rad(std::atan2(-body.x, body.y))) : 3.0f;
                    if (hasHeading && (gap > 1.6f || (freshAim && gap > 0.6f))) A::SET_ENTITY_HEADING(c.actor, aimHdg);
                    else if (hasDesHeading) A::SET_PED_DESIRED_HEADING(c.actor, aimHdg);
                }

                // Strafe while aiming, or hold aim stance with arms up when standing still
                if (hasAimWalkTask) {
                    const bool walking = (in.moveFwd * in.moveFwd + in.moveRight * in.moveRight) > 0.08f;
                    Vec3 go = cpos;
                    float aimSpeed = 0.0f;
                    if (walking) {
                        float mdx = camFx * in.moveFwd + camRx * in.moveRight;
                        float mdy = camFy * in.moveFwd + camRy * in.moveRight;
                        float mlen = std::hypot(mdx, mdy);
                        if (mlen > 0.001f) { mdx /= mlen; mdy /= mlen; }
                        go = Vec3{cpos.x + mdx * 9.0f, cpos.y + mdy * 9.0f, cpos.z};
                        aimSpeed = 1.0f;
                    } else {
                        float adx = aimPos.x - cpos.x, ady = aimPos.y - cpos.y;
                        float an = std::max(0.1f, std::hypot(adx, ady));
                        go = Vec3{cpos.x + (adx / an) * 20.0f, cpos.y + (ady / an) * 20.0f, cpos.z};
                        aimSpeed = 0.0f;
                    }
                    // Walking: another direction, or near the end of the last order. Standing: only far off.
                    const float oldX = c.lastAimGo.x - cpos.x, oldY = c.lastAimGo.y - cpos.y;
                    const float leftToGo = std::hypot(oldX, oldY);
                    const float turned = angle_diff_rad(wrap_rad(std::atan2(oldY, oldX)),
                                                        wrap_rad(std::atan2(go.y - cpos.y, go.x - cpos.x)));
                    const bool goMoved = walking ? turned > 0.40f || leftToGo < 3.0f : false;
                    // How far the view has turned since the arms were last told where to point. The shot goes to the
                    // middle of the view whatever the arms do, so a few degrees can wait: each new order jerks them.
                    const Vec3 was{c.lastAimTarget.x - cpos.x, c.lastAimTarget.y - cpos.y, c.lastAimTarget.z - cpos.z};
                    const Vec3 is{aimPos.x - cpos.x, aimPos.y - cpos.y, aimPos.z - cpos.z};
                    const float lengths = std::sqrt(view_hud::dot3(was, was) * view_hud::dot3(is, is));
                    const float off = lengths > 0.01f ? std::acos(clampf(view_hud::dot3(was, is) / lengths, -1.0f, 1.0f)) : 1.0f;
                    const auto age = tNow - c.lastAimTaskMs;
                    const bool aimMoved = (off > 0.05f && age >= 350) || (off > 0.20f && age >= 160);
                    const bool reloading = tNow < c.reloadUntilMs;  // a new task would cut the reload short
                    if (freshAim || (!reloading && (walking != c.lastAimWalking || (goMoved && age >= 250) || aimMoved || age >= 6000))) {
                        A::TASK_GO_TO_COORD_WHILE_AIMING_AT_COORD(c.actor, go, aimPos, aimSpeed, 0.5f, 0, freshAim ? 0 : 1, 0, Ref{});
                        c.lastAimTaskMs = tNow;
                        c.lastAimGo = go;
                        c.lastAimTarget = aimPos;
                        c.lastAimWalking = walking;
                    }
                }

                if (in.fire && !c.shotBlocked) {
                    fire_clone_weapon(c, w, c.aimHit, tNow, hasWpnGroup, hasMaxClip, hasReload, hasWpnEnt, hasShootIgnore, hasShootBullet, realAmmo,
                                      player, clones, aimFlags.shapeTest);
#ifdef TWINPORT_TEST_HOOKS
                    if (c.lastShotMs == tNow && valid(c.shotTarget) && !c.shotBlocked) {
                        // What the bullet line meets first, and the target's head height against the aim point.
                        Vec3 from = clone_muzzle(c.actor, hasWpnEnt), to = c.shotAt, at{};
                        bullet_segment(from, to);
                        Ref what{};
                        const bool hit = hasShapeTest && probe_shot(from, to, c.actor, c.shotTarget, at, what);
                        const char* met = !hit ? "none" : same(what, c.shotTarget) ? "target"
                                        : same(what, player) ? "P1" : !valid(what) ? "world"
                                        : is_teammate(what, player, clones, {}) ? "mate"
                                        : A::IS_ENTITY_A_VEHICLE(what) ? "vehicle"
                                        : !A::IS_ENTITY_A_PED(what) ? "object"
                                        : A::IS_ENTITY_DEAD(what) ? "body" : "ped";
                        float headDz = 99.0f;
                        if (hasBoneIndex && hasBonePos) {
                            const std::int32_t hi = A::GET_ENTITY_BONE_INDEX_BY_NAME(c.shotTarget, static_cast<std::int32_t>(0x34C53E77u));
                            if (hi >= 0) headDz = A::GET_WORLD_POSITION_OF_ENTITY_BONE(c.shotTarget, hi).z - c.shotAt.z;
                        }
                        char shot[240];
                        std::snprintf(shot, sizeof(shot), "story_probe: test shot P%zu mode=%s target_health=%d dist=%.1f met=%s at=%.1f head_dz=%.2f muzzle_dz=%.2f",
                                      c.slotId + 2, coop_aim::kModeKeys[static_cast<int>(rules.aimMode)],
                                      A::GET_ENTITY_HEALTH(c.shotTarget),
                                      std::sqrt(dist_sq(cpos, A::GET_ENTITY_COORDS(c.shotTarget, true))), met,
                                      hit ? std::sqrt(dist_sq(from, at)) : -1.0f, headDz, from.z - cpos.z);
                        api->log(shot);
                    }
#endif
                }
                continue;
            } else if (c.wasAiming) {
                c.wasAiming = false;
                c.drewToAim = false;
                c.keptLock = c.lastAimLock;
                c.keptMs = tNow;
                c.lastAimLock = {};
                c.shotTarget = {};
                if (hasStand) A::TASK_STAND_STILL(c.actor, -1);
            }

            if (in.jumpPressed && hasJump && (tNow - c.lastJumpMs > 700)) {
                c.lastJumpMs = tNow;
                if (hasMoveRate) A::SET_PED_MOVE_RATE_OVERRIDE(c.actor, 1.0f);
                c.wasMoving = false;
                // Over what stands in the way, in the direction pushed: something at the knees and nothing over the
                // head is climbed; a jump would only bump into it.
                const float jx = camFx * in.moveFwd + camRx * in.moveRight, jy = camFy * in.moveFwd + camRy * in.moveRight;
                const float jl = std::hypot(jx, jy);
                Vec3 ahead = hasForward ? A::GET_ENTITY_FORWARD_VECTOR(c.actor) : Vec3{0, 1, 0};
                if (jl > 0.3f) {
                    ahead = {jx / jl, jy / jl, 0};
                    if (hasHeading) A::SET_ENTITY_HEADING(c.actor, wrap_rad(std::atan2(-ahead.x, ahead.y)));
                }
                bool climb = false;
                if (hasShapeTest && has("TASK_CLIMB") && finite(ahead) && finite(cpos)) {
                    Vec3 at{};
                    const auto wall = [&](float z) {
                        at = {};
                        const Vec3 a{cpos.x, cpos.y, cpos.z + z}, b{cpos.x + ahead.x * 1.4f, cpos.y + ahead.y * 1.4f, cpos.z + z};
                        return probe_line(a, b, c.actor, at) && finite(at) && (at.x || at.y || at.z) && dist_sq(a, at) < 1.35f * 1.35f;
                    };
                    climb = (wall(-0.45f) || wall(0.15f)) && !wall(1.75f);
                }
                if (climb) A::TASK_CLIMB(c.actor, true);
                else A::TASK_JUMP(c.actor, false);
                c.climbCheckMs = climb ? 0 : tNow + 320;
                continue;
            }
            if (c.lastJumpMs) {
                const auto since = tNow - c.lastJumpMs;
                const bool airborne = since < 2000 &&
                    ((hasInAir && A::IS_ENTITY_IN_AIR(c.actor)) ||
                     (hasClimbing && A::IS_PED_CLIMBING(c.actor)) ||
                     (hasFalling && A::IS_PED_FALLING(c.actor)) ||
                     (hasJumping && A::IS_PED_JUMPING(c.actor)) ||
                     (hasVaulting && A::IS_PED_VAULTING(c.actor)));
                if (c.climbCheckMs && tNow >= c.climbCheckMs) {
                    c.climbCheckMs = 0;
                    if (!airborne && has("TASK_CLIMB")) {
                        A::TASK_CLIMB(c.actor, true);
                        c.lastJumpMs = tNow;
                        continue;
                    }
                }
                if (jump_still_running(since, airborne)) continue;
                if (since < 2600) c.lastJumpMs = tNow - 2600; // ended: query the natives only once
            }

            const float inputMag = std::min(1.0f, std::hypot(in.moveFwd, in.moveRight));
            if (inputMag > 0.08f && finite(cpos)) {
                float dx = camFx * in.moveFwd + camRx * in.moveRight;
                float dy = camFy * in.moveFwd + camRy * in.moveRight;
                const float length = std::hypot(dx, dy);
                dx /= length;
                dy /= length;
                const float heading = wrap_rad(std::atan2(-dx, dy));
                if (mode == MoveMode::Anim && hasWalkTask) {
                    if (c.walkWatch.stuck(cpos.x, cpos.y, c.wasMoving && !c.underCloseAttack, tNow) && hasClearTask) {
                        A::CLEAR_PED_TASKS(c.actor, false, false);
                        c.lastTaskHdgRad = -10.0f;  // the task is given again below
                        char line[128];
                        std::snprintf(line, sizeof(line), "story_probe: clone %zu pushes but does not move at %.1f,%.1f,%.1f, walk restarted",
                                      c.slotId + 1, cpos.x, cpos.y, cpos.z);
                        api->log(line);
                    }
                    // 4PlayersCoop v2.0.1 (vyksav), adapted for TwinPort on 2026-12-18.
                    const float pace = in.sprint ? 3.0f : in.walk ? 1.0f : 0.25f + inputMag * 1.75f;
                    if (!c.wasMoving) {
                        c.smoothedWalkPace = pace;
                    } else {
                        const float rate = pace > c.smoothedWalkPace ? 12.0f : 16.0f;
                        c.smoothedWalkPace += (pace - c.smoothedWalkPace) * (1.0f - std::exp(-rate * dt));
                    }
                    if (refresh_walk_task(c, heading, pace, tNow)) {
                        // 0.9.2: a 4.5 m goal made running/sprinting P2 brake for arrival before each refresh.
                        const float lead = 6.0f + pace * 3.5f;  // further than 0.9 s takes them
                        const Vec3 dest{cpos.x + dx * lead, cpos.y + dy * lead, cpos.z};
                        if (!walk_straight(c, cpos, dest, pace)) A::TASK_GO_TO_COORD_ANY_MEANS(c.actor, dest, pace, Ref{}, false, 0, 0.0f);
                        c.lastWalkTaskMs = tNow;
                        c.lastTaskHdgRad = heading;
                        c.lastWalkPace = pace;
                    }
                    if (hasDesHeading) A::SET_PED_DESIRED_HEADING(c.actor, heading);
                    if (hasDesBlend) A::SET_PED_DESIRED_MOVE_BLEND_RATIO(c.actor, c.smoothedWalkPace);
                } else {
                    const float speed = (in.sprint ? 6.5f : 2.4f) * inputMag;
                    const Vec3 next{cpos.x + dx * speed * dt, cpos.y + dy * speed * dt, cpos.z};
                    A::SET_ENTITY_COORDS(c.actor, next, false, false, false, false, -1.0f);
                    if (hasHeading) A::SET_ENTITY_HEADING(c.actor, heading);
                }
                c.wasMoving = true;
            } else if (c.wasMoving) {
                c.wasMoving = false;
                c.lastTaskHdgRad = -10.0f;
                if (mode == MoveMode::Anim) {
                    if (hasDesBlend) A::SET_PED_DESIRED_MOVE_BLEND_RATIO(c.actor, 0.0f);
                    if (hasStand) A::TASK_STAND_STILL(c.actor, -1);
                    else if (hasClearTask) A::CLEAR_PED_TASKS(c.actor, false, false);
                }
            }
        }

        // Teammate blips: one per clone slot, in the colour of its badge where the game has one
        if (hasBlips && tNow >= nextBlipUpdateMs) {
            nextBlipUpdateMs = tNow + 250;
            constexpr const char* kBlipStyles[3] = {"blip_style_companion", "blip_style_activity", "blip_style_objective"};
            for (std::size_t s = 0; s < 3; ++s) {
                Ref owner{};
                for (const auto& c : clones) if (c.slotId == s) owner = c.actor;
                if (rules.markers && valid(owner) && A::DOES_ENTITY_EXIST(owner)) update_team_blip(teamBlips[s], owner, kBlipStyles[s]);
                else if (teamBlips[s].id) remove_team_blip(teamBlips[s]);
            }
        }

        if (storyScene) secondView.stop();
        else if (secondView.on()) {
#ifdef TWINPORT_LABS_KEYS
            // Labs only: F11 and its variants switch to layouts kept out of the public alpha (side by side).
            secondView.poll_layout_key();
#endif
            if (!clones[0].isDowned && valid(clones[0].actor)) {
                const Ref riding = cloneInVehList[0] && hasGetVehUsing
                    ? A::GET_VEHICLE_PED_IS_USING(clones[0].actor, false) : Ref{};
                const Ref seen = valid(riding) ? riding : clones[0].actor;
                if (hasCamCoord && hasCamRot && hasCamFov && gameplayView && !cinematicView && finite(ppos)) {
                    const Vec3 around = valid(playerVehicle) ? A::GET_ENTITY_COORDS(playerVehicle, true) : ppos;
                    secondView.learn(
                        view_hud::from_rotation(A::GET_GAMEPLAY_CAM_COORD(), A::GET_GAMEPLAY_CAM_ROT(2), A::GET_GAMEPLAY_CAM_FOV()),
                        Vec3{around.x, around.y, around.z + (playerInVeh ? SecondView::kRideAnchor : SecondView::kFootAnchor)},
                        p1AimEngaged, playerInVeh, dt);
                }
                secondView.canProbe = hasShapeTest && (valid(riding) || !cloneInVehList[0]);
                secondView.probeIgnore = seen;
                secondView.update(clonePositions[0], hasGetHeading ? A::GET_ENTITY_HEADING(seen) : 0.0f, hasGetHeading, dt,
                                  riding, valid(riding) && hasVehicleSpeed ? A::GET_ENTITY_SPEED(riding) : 0.0f);
                static const bool hasLocalPedLod = shvi::api()->native_exists(kLocalPedLod);
                if (hasLocalPedLod) {
                    shvi::invoke<std::int32_t>(kLocalPedLod,
                        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(shvi::entity_ptr(clones[0].actor))));
                }
            } else {
                secondView.stop();
            }
        }

        // Draw overhead player badges (anchored to exact skel_head bone), lock-on reticles, and break-free prompts.
        // With TwinPort's independent views each view gets its own HUD, projected with its own camera and
        // drawn in its own picture; the classic coop keeps one view and the title's own projection.
        if (menuAvailable && !menu.IsOpen() && hasScreenCoord && !storyScene) {
            shvi::ui::DrawList window;
            constexpr std::int32_t kSkelHeadHash = static_cast<std::int32_t>(0x34C53E77u); // skel_head in build 1794606036
            // Health of each player, read once per frame for the badges and the corner panel.
            const float gaugeDt = lastGaugeMs ? std::min(0.25f, (tNow - lastGaugeMs) / 1000.0f) : 0.0f;
            lastGaugeMs = tNow;
            std::array<Ref, 4> gaugeNow{};
            gaugeNow[0] = player;
            for (const auto& c : clones) if (c.slotId < 3) gaugeNow[c.slotId + 1] = c.actor;
            for (std::size_t i = 0; i < gauges.size(); ++i) {
                if (hasHealthRead && rules.healthBars != coop_health::Mode::Off && valid(gaugeNow[i]) &&
                    A::DOES_ENTITY_EXIST(gaugeNow[i])) {
                    gauges[i].update(A::GET_ENTITY_HEALTH(gaugeNow[i]), A::GET_ENTITY_MAX_HEALTH(gaugeNow[i], false),
                                     gaugeDt, !same(gaugeNow[i], gaugeActors[i]));
                } else {
                    gauges[i] = {};
                }
            }
            gaugeActors = gaugeNow;
            const bool overheadBars = coop_health::overhead(rules.healthBars);

            constexpr shvi::ui::Color kP1Color{90, 235, 255, 245};
            constexpr shvi::ui::Color kCloneColors[3] = {
                {95, 245, 130, 245},
                {190, 160, 255, 245},  // lavender, as the P3 blip
                {245, 110, 235, 245},
            };
            constexpr const char* kCloneTags[3] = {"P2", "P3", "P4"};

            // The views. The title's GET_SCREEN_COORD_FROM_WORLD_COORD follows the camera of the tick being
            // built, which alternates between the two views, so independent views project themselves.
            struct HudView {
                view_hud::Camera cam;
                view_hud::Region region;
                int self = -1;       // the player looking through it (0 P1, n clone slot n - 1), -1 nobody
                Ref selfPed{};
                Vec3 camPos{};
                float fx = 0.0f, fy = 1.0f, rx = 1.0f, ry = 0.0f;  // the camera's ground basis, for the edge arrows
            };
            const bool multiView = secondView.on() && !clones.empty();
            std::array<HudView, 2> views{};
            views[0].selfPed = player;
            views[0].camPos = activeCamPos;
            views[0].fx = camFx, views[0].fy = camFy, views[0].rx = camRx, views[0].ry = camRy;
            const view_hud::Camera gameplayCam = hasCamCoord && hasCamRot && hasCamFov
                ? view_hud::from_rotation(A::GET_GAMEPLAY_CAM_COORD(), A::GET_GAMEPLAY_CAM_ROT(2), A::GET_GAMEPLAY_CAM_FOV())
                : view_hud::Camera{};
            int viewCount = 1;
            if (multiView) {
                views[0].cam = gameplayCam;  // the first player's view is the title's gameplay camera
                views[0].self = 0;
                views[1].cam = secondView.shown;
                views[1].self = clones[0].slotId + 1;
                views[1].selfPed = clones[0].actor;
                for (int i = 0; i < 2; ++i) {
                    auto& v = views[i];
                    v.region = view_hud::region(secondView.layout, secondView.wholeViews, i);
                    v.camPos = v.cam.pos;
                    // Looking straight down, the screen's up is the ground's ahead.
                    Vec3 ahead = std::hypot(v.cam.fwd.x, v.cam.fwd.y) > 0.05f ? v.cam.fwd : v.cam.up;
                    const float len = std::hypot(ahead.x, ahead.y);
                    if (len > 1e-4f) v.fx = ahead.x / len, v.fy = ahead.y / len, v.rx = v.fy, v.ry = -v.fx;
                }
                viewCount = 2;
            }

            // Calibration, every 5 s: the title's projection of P1's chest against the two cameras.
            if (tNow - lastHudCalibMs >= 5000 && finite(ppos)) {
                lastHudCalibMs = tNow;
                const Vec3 at{ppos.x, ppos.y, ppos.z + 0.8f};
                float nx = -1, ny = -1, ax = -1, ay = -1, bx = -1, by = -1;
                const bool native = A::GET_SCREEN_COORD_FROM_WORLD_COORD(at, shvi_p2u(&nx), shvi_p2u(&ny));
                view_hud::project(gameplayCam, at, ax, ay);
                view_hud::project(secondView.shown, at, bx, by);
                char line[200];
                std::snprintf(line, sizeof(line),
                              "story_probe: hud calib native %d %.3f %.3f, P1 camera %.3f %.3f (fov %.1f), P2 camera %.3f %.3f%s",
                              native ? 1 : 0, nx, ny, ax, ay, gameplayCam.fovDeg, bx, by,
                              coopCam.active ? " (coop camera)" : "");
                api->log(line);
            }

            // One view per output (Remote): the second view's HUD goes to the remote client.
            const bool remoteOut = multiView && secondView.layout == 0;
            shvi::ui::DrawList remoteHud;
            for (int vi = 0; vi < viewCount; ++vi) {
                const HudView& v = views[vi];
                if (multiView && !v.cam.ok) continue;  // no camera: no HUD rather than one in the wrong place
                const float W = v.region.w, H = v.region.h;  // the view's picture, in HUD units
                shvi::ui::DrawList reticles;

                // A world point in this view's picture (0..1); the bounds are checked by each caller.
                const auto project = [&](Vec3 p, float& sx, float& sy) -> bool {
                    if (!multiView) return A::GET_SCREEN_COORD_FROM_WORLD_COORD(p, shvi_p2u(&sx), shvi_p2u(&sy));
                    float fx = 0.0f, fy = 0.0f;
                    return view_hud::project(v.cam, p, fx, fy) && v.region.shown(fx, fy, sx, sy);
                };
                // The clone's marks go to the view it plays in: the second player's to the second view.
                const auto ownedHere = [&](std::size_t ci) { return !multiView || (ci == 0) == (vi == 1); };
                const Vec3 selfPos = valid(v.selfPed) && A::DOES_ENTITY_EXIST(v.selfPed)
                    ? A::GET_ENTITY_COORDS(v.selfPed, true) : Vec3{};
                const int originWho = multiView ? v.self : 0;  // the distances are counted from this player

                const auto append_head_badge = [&](Ref ped, bool inVehNow, shvi::ui::Color accent, const char* label,
                                                   const coop_health::Gauge& gauge) {
                    if (!valid(ped) || !A::DOES_ENTITY_EXIST(ped)) return;
                    const Vec3 basePos = A::GET_ENTITY_COORDS(ped, true);
                    if (!finite(basePos)) return;
                    Vec3 anchor{basePos.x, basePos.y, basePos.z + (inVehNow ? 0.95f : 1.05f)};
                    if (hasBoneIndex && hasBonePos) {
                        const std::int32_t headIdx = A::GET_ENTITY_BONE_INDEX_BY_NAME(ped, kSkelHeadHash);
                        if (headIdx >= 0) {
                            const Vec3 headPos = A::GET_WORLD_POSITION_OF_ENTITY_BONE(ped, headIdx);
                            if (finite(headPos) && dist_sq(headPos, basePos) < 4.0f) {
                                anchor = Vec3{headPos.x, headPos.y, headPos.z + (inVehNow ? 0.40f : 0.32f)};
                            }
                        }
                    }
                    float sx = 0.0f, sy = 0.0f;
                    if (!project(anchor, sx, sy)) return;
                    if (sx < 0.02f || sx > 0.98f || sy < 0.03f || sy > 0.96f) return;
                    sx *= W, sy *= H;

                    using Cmd = shvi::ui::DrawCmd;
                    const std::size_t len = std::strlen(label);
                    const float badgeW = std::max(0.024f, 0.012f + static_cast<float>(len) * 0.0056f);
                    constexpr float badgeH = 0.022f;
                    const float bx = sx - badgeW * 0.5f;
                    const bool bar = overheadBars && gauge.maximum;
                    const float by = std::max(0.f, sy - badgeH - (bar ? 0.012f : 0.004f));
                    // Translucent dark pill + colored top accent + centered label + downward head pointer
                    reticles.push_back({Cmd::Rect, bx, by, badgeW, badgeH, {12, 14, 18, 195}, {}});
                    reticles.push_back({Cmd::Rect, bx, by, badgeW, 0.0024f, accent, {}});
                    if (bar) {
                        reticles.push_back({Cmd::Rect, bx, by + badgeH, badgeW, 0.008f, {12, 14, 18, 215}, {}});
                        append_health_bar(reticles, gauge, bx + 0.001f, by + badgeH + 0.0015f, badgeW - 0.002f, 0.005f);
                    }
                    reticles.push_back({Cmd::Rect, sx - 0.0012f, by + badgeH + (bar ? 0.008f : 0.f), 0.0024f, 0.0045f, accent, {}});
                    Cmd txt{};
                    txt.kind = Cmd::Text;
                    txt.x = sx;
                    txt.y = by + 0.0040f;
                    txt.scale = 0.24f;
                    txt.font = shvi::ui::font::Bold;
                    txt.color = accent;
                    txt.align = shvi::ui::Align::Center;
                    txt.text = label;
                    reticles.push_back(std::move(txt));
                };

                // The player's own marker is hidden in their own view, unless they are down.
                if (!clones.empty() || coopCam.active) {
                    if (p1Down.down) {
                        const std::string downLbl = p1Down.percent > 0
                            ? trf("hud.reviving", "REVIVING P{0} {1}%", {"1", std::to_string(p1Down.percent)})
                            : trf("hud.down", "P{0} DOWN", {"1"});
                        append_head_badge(player, playerInVeh, {245, 95, 95, 245}, downLbl.c_str(), gauges[0]);
                    } else if (v.self != 0) append_head_badge(player, playerInVeh, kP1Color, "P1", gauges[0]);
                    for (std::size_t idx = 0; idx < clones.size(); ++idx) {
                        const auto& c = clones[idx];
                        if (c.slotId >= 3) continue;
                        const bool cInVeh = idx < cloneInVehList.size() && cloneInVehList[idx];
                        if (c.isDowned) {
                            const std::string who = std::to_string(c.slotId + 2);
                            const std::string downLbl = c.revivePercent > 0
                                ? trf("hud.reviving", "REVIVING P{0} {1}%", {who, std::to_string(c.revivePercent)})
                                : trf("hud.down", "P{0} DOWN", {who});
                            append_head_badge(c.actor, cInVeh, {245, 95, 95, 245}, downLbl.c_str(), gauges[c.slotId + 1]);
                        } else if (v.self != c.slotId + 1) {
                            append_head_badge(c.actor, cInVeh, kCloneColors[c.slotId], kCloneTags[c.slotId], gauges[c.slotId + 1]);
                        }
                    }
                }

                // Corner panel: one compact row per player, below the game's upper-right counters.
                if (coop_health::hud(rules.healthBars) && !clones.empty()) {
                    using namespace shvi::ui;
                    constexpr float width = 0.120f, rowH = 0.024f;
                    const float left = W - 0.030f - width;
                    constexpr Color kTags[4] = {{90, 235, 255, 245}, {95, 245, 130, 245}, {190, 160, 255, 245}, {245, 110, 235, 245}};
                    float y = 0.275f;
                    for (std::size_t i = 0; i < gauges.size(); ++i) {
                        if (!gauges[i].maximum) continue;
                        reticles.push_back({DrawCmd::Rect, left, y, width, rowH, {4, 7, 5, 205}, {}});
                        reticles.push_back({DrawCmd::Rect, left, y, 0.0018f, rowH, kTags[i], {}});
                        reticles.push_back({DrawCmd::Text, left + 0.006f, y + 0.003f, 0, 0, kTags[i],
                                            "P" + std::to_string(i + 1), 0.25f, font::Bold, Align::Left});
                        append_health_bar(reticles, gauges[i], left + 0.027f, y + 0.009f, 0.060f, 0.006f);
                        char percent[8];
                        std::snprintf(percent, sizeof(percent), "%d%%", static_cast<int>(std::round(gauges[i].fraction * 100)));
                        reticles.push_back({DrawCmd::Text, left + width - 0.006f, y + 0.003f, 0, 0, {226, 248, 230, 255},
                                            percent, 0.24f, font::Bold, Align::Right});
                        y += rowH + 0.003f;
                    }
                }

                // Arrows on the picture's edge for players out of view, and a warning past 80 m from the
                // view's own player (P1 in the classic coop)
                if (rules.markers && (!clones.empty() || coopCam.active)) {
                    const auto append_offscreen = [&](Ref ped, shvi::ui::Color color, const char* tag, bool withDistance) {
                        if (!valid(ped) || !A::DOES_ENTITY_EXIST(ped)) return;
                        const Vec3 pos = A::GET_ENTITY_COORDS(ped, true);
                        if (!finite(pos)) return;
                        float sx = 0.0f, sy = 0.0f;
                        if (project(Vec3{pos.x, pos.y, pos.z + 0.3f}, sx, sy) &&
                            sx >= 0.03f && sx <= 0.97f && sy >= 0.04f && sy <= 0.96f) return;
                        const float dx = pos.x - v.camPos.x, dy = pos.y - v.camPos.y;
                        const auto marker = coop_tracking::edge_marker(dx * v.rx + dy * v.ry, dx * v.fx + dy * v.fy, 0.07f, W, H);
                        std::string label = tag;
                        if (withDistance && finite(selfPos)) label += " " + coop_tracking::distance_text(std::sqrt(dist_sq(selfPos, pos)));
                        coop_tracking::append_edge_arrow(reticles, marker, color, label, W, H);
                    };
                    float warnY = 0.085f;
                    const auto warn_far = [&](Ref ped, shvi::ui::Color color, const char* tag) {
                        if (!valid(ped) || !finite(selfPos)) return;
                        const Vec3 cp = A::GET_ENTITY_COORDS(ped, true);
                        const float meters = finite(cp) ? std::sqrt(dist_sq(selfPos, cp)) : 0.0f;
                        if (meters <= 80.0f) return;
                        std::string warn = trf("hud.far_away", "{0} is far away: {1}", {tag, coop_tracking::distance_text(meters)});
                        shvi::ui::DrawCmd text{};
                        text.kind = shvi::ui::DrawCmd::Text;
                        text.x = 0.5f * W;
                        text.y = warnY;
                        text.scale = 0.28f;
                        text.font = shvi::ui::font::Bold;
                        text.color = color;
                        text.align = shvi::ui::Align::Center;
                        text.text = std::move(warn);
                        reticles.push_back(std::move(text));
                        warnY += 0.03f;
                    };
                    if (v.self != 0) append_offscreen(player, kP1Color, "P1", multiView);
                    if (originWho != 0) warn_far(player, kP1Color, "P1");
                    for (const auto& c : clones) {
                        if (c.slotId >= 3 || v.self == c.slotId + 1) continue;
                        append_offscreen(c.actor, kCloneColors[c.slotId], kCloneTags[c.slotId], true);
                        warn_far(c.actor, kCloneColors[c.slotId], kCloneTags[c.slotId]);
                    }
                }

                const auto in_picture = [&](Vec3 p, float& sx, float& sy) {
                    if (!finite(p) || !project(p, sx, sy) || sx < 0.02f || sx > 0.98f || sy < 0.02f || sy > 0.98f) return false;
                    sx *= W, sy *= H;
                    return true;
                };
                const auto append_lock_reticle = [&](Ref target, shvi::ui::Color color, const char* tag) {
                    if (!valid(target) || !A::DOES_ENTITY_EXIST(target)) return;
                    float sx = 0.0f, sy = 0.0f;
                    if (in_picture(target_aim_point(target, hasHumanPed), sx, sy))
                        coop_menu::Menu::AppendReticle(reticles, sx, sy, color, tag);
                };
                // With nothing locked, the mark sits where the shot goes, so every player sees their aim.
                const auto append_aim_reticle = [&](Vec3 at, shvi::ui::Color color, const char* tag, bool onTarget = false) {
                    float sx = 0.0f, sy = 0.0f;
                    if ((at.x != 0.0f || at.y != 0.0f) && in_picture(at, sx, sy)) {
                        if (!onTarget) color.a = 150;
                        coop_menu::Menu::AppendReticle(reticles, sx, sy, color, tag);
                    }
                };
                if (vi == 0 && coopCam.active && valid(protCombat.aimLock)) {
                    append_lock_reticle(protCombat.aimLock, {80, 235, 255, 235},
                                        protCombat.usingKeyboard ? "P1 [Q/E]" : "P1 [LB/RB]");
                } else if (vi == 0 && coopCam.active && protCombat.wasAiming) {
                    append_aim_reticle(protCombat.lastAimTarget, {80, 235, 255, 235}, "P1");
                }
                std::vector<std::pair<float, float>> placedLabels;
                for (std::size_t ci = 0; ci < clones.size(); ++ci) {
                    const auto& c = clones[ci];
                    if (!ownedHere(ci)) continue;
                    // The cross sits where the player aims; their target, if any, wears their colour.
                    if (c.wasAiming && c.slotId < 3) {
                        const bool held = valid(c.shotTarget) && A::DOES_ENTITY_EXIST(c.shotTarget);
                        const bool centred = multiView && vi == 1;
                        if (centred) coop_menu::Menu::AppendReticle(reticles, 0.5f * W, 0.5f * H, {255, 255, 255, 230}, "");
                        else if (!held) append_aim_reticle(c.aimLine, kCloneColors[c.slotId], kCloneTags[c.slotId], false);
                        const Vec3 tp = held ? target_aim_point(c.shotTarget, hasHumanPed) : Vec3{};
                        float sx = 0.0f, sy = 0.0f;
                        if (held && in_picture(tp, sx, sy)) {
                            // Labels of nearby targets (same enemy or two side by side) stack instead of overlapping.
                            int row = 0;
                            for (const auto& [px, py] : placedLabels)
                                if (std::fabs(px - sx) < 0.11f && std::fabs(py - sy) < 0.06f) ++row;
                            placedLabels.push_back({sx, sy});
                            shvi::ui::Color color = kCloneColors[c.slotId];
                            std::string label = kCloneTags[c.slotId];
                            if (c.shotBlocked) {
                                color.a = 130;
                                label = trf("hud.aim_blocked", "{0}: teammate in the way", {label});
                            }
                            coop_menu::Menu::AppendTargetMark(reticles, sx, sy, std::sqrt(dist_sq(v.camPos, tp)), row, color,
                                                              label);
                        }
                    }
                    if (c.underCloseAttack && valid(c.actor) && A::DOES_ENTITY_EXIST(c.actor) && c.slotId < 3) {
                        const Vec3 cp = A::GET_ENTITY_COORDS(c.actor, true);
                        float sx = 0.0f, sy = 0.0f;
                        if (finite(cp) && project(Vec3{cp.x, cp.y, cp.z + 1.05f}, sx, sy) &&
                            sx >= 0.02f && sx <= 0.90f && sy >= 0.05f && sy <= 0.95f) {
                            reticles.push_back({shvi::ui::DrawCmd::Text, sx * W, sy * H, 0, 0, {255, 230, 80, 255},
                                                trf("hud.break_free", "C{0}: Square/X/Space break free!", {std::to_string(c.slotId + 1)})});
                        }
                    }
                }

                // The second player's weapon: the title draws only the first player's.
                if (multiView && vi == 1 && clones[0].slotId < 3) {
                    const auto& c = clones[0];
                    const auto& bag = bags[c.slotId];
                    std::uint32_t weapon = 0;
                    if (c.weaponWheel.open) {
                        coop_wheel::append_wheel(reticles, wheel_slots(c.weaponWheel, bag, rules.unlimitedAmmo, c.clipWeapon == bag.held ? c.clipAmmoLeft : -1),
                                                 c.weaponWheel.slot, upper_ascii(c.trunkOpen ? tr("wheel.trunk", "Trunk: Y takes it") : tr("wheel.title", "Weapons")),
                                                 upper_ascii(tr("wheel.in_hand", "In hand")), W, H);
                    } else if (!c.away && hasGetCurWpn && A::GET_CURRENT_PED_WEAPON(c.actor, shvi_p2u(&weapon), 0, false) && is_firearm_weapon(weapon)) {
                        const auto* known = coop_inventory::find(weapon);
                        const auto kind = known ? known->kind : coop_inventory::Kind::Rifle;
                        const std::uint32_t ammoType = hasAmmoStock ? A::GET_PED_AMMO_TYPE_FROM_WEAPON(c.actor, weapon) : 0;
                        const int stock = ammoType ? A::GET_PED_AMMO_BY_TYPE(c.actor, ammoType) : -1;
                        if (kind != coop_inventory::Kind::Melee) {
                            int cap = hasMaxClip ? A::GET_MAX_AMMO_IN_CLIP(c.actor, weapon) : 30;
                            if (cap <= 0 || cap > 500) cap = 30;
                            const bool counted = !rules.unlimitedAmmo && stock >= 0;
                            int clip = c.clipWeapon == weapon ? c.clipAmmoLeft : cap;
                            if (counted) clip = std::clamp(clip, 0, stock);
                            // A magazine being changed is empty until it is in.
                            if (c.reloadStartMs && c.clipWeapon == weapon) clip = 0;
                            coop_wheel::append_ammo(reticles, kind, std::to_string(clip), counted ? std::to_string(std::max(0, stock - clip)) : std::string{}, W);
                        }
                    }
                    if (!c.weaponWheel.open && !(weaponWheelEnabled && valid(c.targetVeh)))
                        if (const auto prompt = prompt_text(c); !prompt.empty()) {
                            const auto what = nears[c.slotId].what;
                            coop_wheel::append_prompt(reticles, what == Near::What::Gun || what == Near::What::Item ? "L1" : "Y", prompt, W, H);
                        }
                    // Their own map: north up, the roads the game's traffic knows, player 1, enemies and the waypoint.
                    float mapTop = H;
                    if (const Vec3 me = A::GET_ENTITY_COORDS(c.actor, true); finite(me)) {
                        coop_wheel::MapView map;
                        const float reach = kRoadReach * kRoadCell;
                        const auto put = [&](Vec3 p) { return std::pair{(p.x - me.x) / reach, (p.y - me.y) / reach}; };
                        const int cx = static_cast<int>(std::floor(me.x / kRoadCell)), cy = static_cast<int>(std::floor(me.y / kRoadCell));
                        for (int y = cy - kRoadReach; y <= cy + kRoadReach; ++y)
                            for (int x = cx - kRoadReach; x <= cx + kRoadReach;) {
                                const auto road = [&](int at) { const auto it = roads.find({at, y}); return it != roads.end() && it->second.road; };
                                if (!road(x)) { ++x; continue; }
                                int end = x;
                                while (end <= cx + kRoadReach && road(end)) ++end;
                                map.roads.push_back({(x * kRoadCell - me.x) / reach, (y * kRoadCell - me.y) / reach, (end - x) * kRoadCell / reach, kRoadCell / reach});
                                x = end;
                            }
                        const Vec3 f = hasForward ? A::GET_ENTITY_FORWARD_VECTOR(c.actor) : Vec3{0, 1, 0};
                        map.headX = f.x, map.headY = f.y;
                        for (const auto& a : armedPeds) {
                            if (!A::DOES_ENTITY_EXIST(a.ped) || (hasIsDead && A::IS_ENTITY_DEAD(a.ped)) || !is_hostile_to_team(a.ped, player, clones, aimFlags)) continue;
                            const auto [x, y] = put(A::GET_ENTITY_COORDS(a.ped, true));
                            if (std::fabs(x) < 1 && std::fabs(y) < 1) map.marks.push_back({x, y, {235, 60, 60, 255}});
                        }
                        if (has("IS_WAYPOINT_ACTIVE") && has("_GET_WAYPOINT_COORDS") && A::IS_WAYPOINT_ACTIVE()) {
                            const Vec3 w = A::_GET_WAYPOINT_COORDS();
                            if (finite(w)) { const auto [x, y] = put(w); map.marks.push_back({x, y, {200, 90, 255, 255}}); }
                        }
                        if (valid(player)) { const auto [x, y] = put(A::GET_ENTITY_COORDS(player, true)); map.marks.push_back({x, y, {80, 235, 255, 255}}); }
                        mapTop = coop_wheel::append_map(reticles, map, H, static_cast<float>(rules.mapScale) / 100.0f);
                    }
                    if (tNow < c.noticeUntilMs) coop_wheel::append_notice(reticles, c.notice, mapTop + 0.10f, (c.noticeUntilMs - tNow) / 500.0f);
                    if (c.leavePercent > 0) {
                        coop_wheel::append_text(reticles, 0.5f * W, 0.12f, tr("hud.leaving", "Keep holding START to leave"), 0.34f,
                                                coop_wheel::kWhite, shvi::ui::Align::Center);
                        reticles.push_back({shvi::ui::DrawCmd::Rect, 0.5f * W - 0.10f, 0.165f, 0.20f, 0.007f, {10, 10, 16, 200}, {}});
                        reticles.push_back({shvi::ui::DrawCmd::Rect, 0.5f * W - 0.10f, 0.165f, 0.002f * c.leavePercent, 0.007f, coop_wheel::kPink, {}});
                    }
                }
                if (tNow < callHintUntilMs && vi == 0 && multiView) {
                    const char* who = clones[0].independentModel == kModelLucia ? "Lucia" : "Jason";
                    coop_wheel::append_text(reticles, 0.5f * W, 0.30f * H, trf("hud.call_partner", "Call {0} on your phone and ask to meet:", {who}), 0.36f,
                                            coop_wheel::kWhite, shvi::ui::Align::Center);
                    coop_wheel::append_text(reticles, 0.5f * W, 0.30f * H + 0.045f, tr("hud.call_partner2", "player 2 takes their clothes when they arrive"), 0.36f,
                                            coop_wheel::kWhite, shvi::ui::Align::Center);
                }
                if (p1Down.down && vi == 0) {
                    coop_wheel::append_text(reticles, 0.5f * W, 0.62f * H, tr("hud.p1_down", "You are down: a teammate can revive you"), 0.36f,
                                            coop_wheel::kWhite, shvi::ui::Align::Center);
                }

                // One output per view: the window shows both pictures when split; a separate viewer
                // (Remote) gets only the frames, so the second view's HUD stays off this window.
                if (vi == 0 || !remoteOut) view_hud::place(window, reticles, v.region);
                else remoteHud = std::move(reticles);
            }
            if (remoteOut) view_hud::publish_remote(remoteHud);
            if (!window.empty()) shvi::ui::Submit(menuRenderer, window);
            log_missing_translations(api);
        }
    }
}

} // namespace

extern "C" SHVI_PLUGIN_EXPORT int shvi_plugin_load(const shvi_api* api) {
    if (!shvi_api_compatible(api) || !SHVI_API_HAS(api, native_exists) || !api->native_exists)
        return SHVI_E_ABI_MISMATCH;
    shvi::api() = api;
    const char* demo = std::getenv("LARP_COOP_DEMO");
    g_demoEnabled = demo && std::string_view(demo) == "1";
    if (SHVI_API_HAS(api, keyboard_register) && api->keyboard_register) {
        g_keyboardRegistered = api->keyboard_register(&on_key, nullptr) == SHVI_OK;
    }
    api->log("story_probe: loaded (protected drivers, exact NPC appearance with actor handback and persistent dynamic camera)");
    if (g_demoEnabled) api->log("story_probe: main input transfer enabled for testing");
    return api->script_register(SHVI_THIS_MODULE, run, nullptr);
}
