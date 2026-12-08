#include "config.h"
#include "log.h"
#include "vrmath.h"
#include <windows.h>
#include <xinput.h>
#include <cctype>
#include <cmath>

namespace ervr {

namespace {
Config g_cfg;

std::string Upper(std::string s) { for (auto& c : s) c = (char)toupper((unsigned char)c); return s; }

std::string GetS(const wchar_t* ini, const wchar_t* sec, const wchar_t* key, const std::string& def) {
    wchar_t buf[512]{};
    std::wstring wdef(def.begin(), def.end());
    GetPrivateProfileStringW(sec, key, wdef.c_str(), buf, 512, ini);
    std::string out;
    for (wchar_t* p = buf; *p; ++p) out.push_back((char)*p);
    while (!out.empty() && isspace((unsigned char)out.back())) out.pop_back();
    size_t i = 0; while (i < out.size() && isspace((unsigned char)out[i])) ++i;
    return out.substr(i);
}
float GetF(const wchar_t* ini, const wchar_t* sec, const wchar_t* key, float def) {
    std::string s = GetS(ini, sec, key, "");
    if (s.empty()) return def;
    try { return std::stof(s); } catch (...) { return def; }
}
int GetI(const wchar_t* ini, const wchar_t* sec, const wchar_t* key, int def) {
    std::string s = GetS(ini, sec, key, "");
    if (s.empty()) return def;
    try { return (int)std::stol(s, nullptr, 0); } catch (...) { return def; }
}
bool GetB(const wchar_t* ini, const wchar_t* sec, const wchar_t* key, bool def) {
    std::string s = Upper(GetS(ini, sec, key, ""));
    if (s.empty()) return def;
    return s == "1" || s == "TRUE" || s == "YES" || s == "ON";
}
} // namespace

uint16_t ParseXInputButton(const std::string& raw) {
    std::string n = Upper(raw);
    if (n == "A") return XINPUT_GAMEPAD_A;
    if (n == "B") return XINPUT_GAMEPAD_B;
    if (n == "X") return XINPUT_GAMEPAD_X;
    if (n == "Y") return XINPUT_GAMEPAD_Y;
    if (n == "LB" || n == "L1") return XINPUT_GAMEPAD_LEFT_SHOULDER;
    if (n == "RB" || n == "R1") return XINPUT_GAMEPAD_RIGHT_SHOULDER;
    if (n == "LS" || n == "L3") return XINPUT_GAMEPAD_LEFT_THUMB;
    if (n == "RS" || n == "R3") return XINPUT_GAMEPAD_RIGHT_THUMB;
    if (n == "START" || n == "MENU") return XINPUT_GAMEPAD_START;
    if (n == "BACK" || n == "SELECT" || n == "VIEW") return XINPUT_GAMEPAD_BACK;
    if (n == "DPAD_UP" || n == "UP") return XINPUT_GAMEPAD_DPAD_UP;
    if (n == "DPAD_DOWN" || n == "DOWN") return XINPUT_GAMEPAD_DPAD_DOWN;
    if (n == "DPAD_LEFT" || n == "LEFT") return XINPUT_GAMEPAD_DPAD_LEFT;
    if (n == "DPAD_RIGHT" || n == "RIGHT") return XINPUT_GAMEPAD_DPAD_RIGHT;
    if (n == "LT" || n == "L2") return VP_LT;
    if (n == "RT" || n == "R2") return VP_RT;
    return 0;
}

const char* XInputButtonName(uint16_t m) {
    switch (m) {
    case XINPUT_GAMEPAD_A: return "A"; case XINPUT_GAMEPAD_B: return "B";
    case XINPUT_GAMEPAD_X: return "X"; case XINPUT_GAMEPAD_Y: return "Y";
    case XINPUT_GAMEPAD_LEFT_SHOULDER: return "LB"; case XINPUT_GAMEPAD_RIGHT_SHOULDER: return "RB";
    case XINPUT_GAMEPAD_LEFT_THUMB: return "LS"; case XINPUT_GAMEPAD_RIGHT_THUMB: return "RS";
    case XINPUT_GAMEPAD_START: return "START"; case XINPUT_GAMEPAD_BACK: return "BACK";
    case XINPUT_GAMEPAD_DPAD_UP: return "DPAD_UP"; case XINPUT_GAMEPAD_DPAD_DOWN: return "DPAD_DOWN";
    case XINPUT_GAMEPAD_DPAD_LEFT: return "DPAD_LEFT"; case XINPUT_GAMEPAD_DPAD_RIGHT: return "DPAD_RIGHT";
    case VP_LT: return "LT"; case VP_RT: return "RT";
    default: return "none";
    }
}

void Config::Load(const std::wstring& path) {
    this->iniPath = path;
    const wchar_t* ini = path.c_str();
    logLevel   = GetS(ini, L"General", L"LogLevel", logLevel);
    vrRuntime  = GetS(ini, L"General", L"VRRuntime", vrRuntime);
    enabled    = GetB(ini, L"General", L"Enabled", enabled);
    pollHz     = GetI(ini, L"General", L"PollHz", pollHz);

    vrStereoMode     = GetS(ini, L"VR", L"StereoMode", vrStereoMode);
    // Single-frame stereo is the default from 0.9.0. An installed ERVR.ini outlives updates and every earlier one
    // shipped StereoMode=full, so an ini without the marker moves to replay once - written back, so the launcher
    // shows it - and gets the marker: Full stereo chosen after that stays (the shipped ini carries the marker).
    if (GetS(ini, L"VR", L"StereoModeDefault", "").empty() && GetFileAttributesW(ini) != INVALID_FILE_ATTRIBUTES) {
        if (vrStereoMode == "full") {
            vrStereoMode = "replay";
            WritePrivateProfileStringW(L"VR", L"StereoMode", L"replay", ini);
            stereoModeMoved = true;
        }
        WritePrivateProfileStringW(L"VR", L"StereoModeDefault", L"replay", ini);
    }
    replaySimulateOnce = GetS(ini, L"VR", L"ReplaySimulateOnce", replaySimulateOnce);
    vrAsyncSubmit    = GetB(ini, L"VR", L"AsyncSubmit", vrAsyncSubmit);
    vrRenderScale    = GetF(ini, L"VR", L"RenderScale", vrRenderScale);
    vrWorldScale     = GetF(ini, L"VR", L"WorldScale", vrWorldScale);
    vrPairRateHz     = GetI(ini, L"VR", L"PairRateHz", vrPairRateHz);
    vrCinemaDistance = GetF(ini, L"VR", L"CinemaDistance", vrCinemaDistance);
    vrCinemaWidth    = GetF(ini, L"VR", L"CinemaWidth", vrCinemaWidth);
    vrShowFpsOverlay = GetB(ini, L"VR", L"ShowFpsOverlay", vrShowFpsOverlay);
    vrShowHeadsetFpsPanel = GetB(ini, L"VR", L"ShowHeadsetFpsPanel", true);
    vrMirrorWindow   = GetB(ini, L"VR", L"MirrorWindow", vrMirrorWindow);
    vrHeadsetRefreshHz = GetI(ini, L"VR", L"HeadsetRefreshHz", vrHeadsetRefreshHz);
    vrLimiterFollowsHeadset = GetB(ini, L"VR", L"LimiterFollowsHeadset", vrLimiterFollowsHeadset);
    vrXrDebug        = GetB(ini, L"VR", L"XrDebug", vrXrDebug);
    vrFovDeg         = GetF(ini, L"VR", L"FovDeg", vrFovDeg);
    vrFovAxis        = GetS(ini, L"VR", L"FovAxis", vrFovAxis);
    vrGameRasterRefHeight = GetF(ini, L"VR", L"GameRasterRefHeight", vrGameRasterRefHeight);
    vrIpdMm          = GetF(ini, L"VR", L"IpdMm", vrIpdMm);
    vrColorFix       = GetS(ini, L"VR", L"ColorFix", vrColorFix);
    vrGameRes        = GetS(ini, L"VR", L"GameRes", vrGameRes);
    vrGameResScale   = GetF(ini, L"VR", L"GameResScale", vrGameResScale);
    vrGameResShape   = GetS(ini, L"VR", L"GameResShape", vrGameResShape);
    vrPass2Characters = GetB(ini, L"VR", L"Pass2Characters", vrPass2Characters);
    vrGameResOversize = GetB(ini, L"VR", L"GameResOversize", vrGameResOversize);
    vrGameResScan    = GetB(ini, L"VR", L"GameResScan", vrGameResScan);
    vrGameResScanSeconds = GetF(ini, L"VR", L"GameResScanSeconds", vrGameResScanSeconds);
    vrGameResAspectFix = GetB(ini, L"VR", L"GameResAspectFix", vrGameResAspectFix);
    vrPass2Keep      = GetS(ini, L"VR", L"Pass2Keep", vrPass2Keep);
    vrPass2FullFrame = GetB(ini, L"VR", L"Pass2FullFrame", vrPass2FullFrame);
    vrPass2Dt        = GetF(ini, L"VR", L"Pass2Dt", vrPass2Dt);
    vrPass2FullFrameKeep = GetS(ini, L"VR", L"Pass2FullFrameKeep", vrPass2FullFrameKeep);
    vrPass2SafeKeep = GetS(ini, L"VR", L"Pass2SafeKeep", vrPass2SafeKeep);
    // An installed ERVR.ini outlives updates, and 0.6.0's spelled both keep sets out with the event
    // manager (25) gated: doors, levers, lifts and new graces stopped answering the interact button.
    // That value, and the 16-25 workaround posted for it (which brought the stuck popup back), give way
    // to the current default; any other value written there is the player's own and stays.
    // 0.7.5 retires every earlier built-in set too (0.6.5-0.7.4 ran game logic in the second eye's pass: the
    // interaction bugs and the co-op crashes of 2026-11-06/07), so a copy of one written out by hand moves along.
    {
        static const char* const kRetiredFull[] = {
            "0-7,10-14,16-21,27,37-38,43,45-46,48-63,65-79,81,83-84,86-88,95-96,98,106-109,113-125,127-132,141-142,144-160,164,168",
            "0-7,10-14,16-25,27,37-38,43,45-46,48-63,65-79,81,83-84,86-88,95-96,98,106-109,113-125,127-132,141-142,144-160,164,168",
            "0-7,10-14,16-21,25,27,37-38,43,45-46,48-63,65-79,81,83-84,86-88,95-96,98,106-109,113-125,127-132,141-142,144-160,164,168",
        };
        static const char* const kRetiredSafe[] = {
            "0-7,10-14,16-21,27,37-38,43,45-46,48-63,65-79,81,83-84,86-88,95-96,98,106-109,113-117,119-122,127-132,141-142,144-160,164,168",
            "0-7,10-14,16-25,27,37-38,43,45-46,48-63,65-79,81,83-84,86-88,95-96,98,106-109,113-117,119-122,127-132,141-142,144-160,164,168",
            "0-7,10-14,16-21,25,27,37-38,43,45-46,48-63,65-79,81,83-84,86-88,95-96,98,106-109,113-117,119-122,127-132,141-142,144-160,164,168",
        };
        const Config defaults;
        pass2KeepNote.clear();
        for (const char* s : kRetiredFull)
            if (vrPass2FullFrameKeep == s) { vrPass2FullFrameKeep = defaults.vrPass2FullFrameKeep; pass2KeepNote = "Pass2FullFrameKeep"; }
        for (const char* s : kRetiredSafe)
            if (vrPass2SafeKeep == s) {
                vrPass2SafeKeep = defaults.vrPass2SafeKeep;
                pass2KeepNote += pass2KeepNote.empty() ? "Pass2SafeKeep" : " and Pass2SafeKeep";
            }
    }
    vrPass2SafeSeconds = GetF(ini, L"VR", L"Pass2SafeSeconds", vrPass2SafeSeconds);
    vrPass2SpawnGraceSeconds = GetF(ini, L"VR", L"Pass2SpawnGraceSeconds", vrPass2SpawnGraceSeconds);
    vrPass2MenuGraceSeconds = GetF(ini, L"VR", L"Pass2MenuGraceSeconds", vrPass2MenuGraceSeconds);
    vrPass2WarpGraceSeconds = GetF(ini, L"VR", L"Pass2WarpGraceSeconds", vrPass2WarpGraceSeconds);
    vrPass2CoopGraceSeconds = GetF(ini, L"VR", L"Pass2CoopGraceSeconds", vrPass2CoopGraceSeconds);
    vrPass2CoopSafe = GetB(ini, L"VR", L"Pass2CoopSafe", vrPass2CoopSafe);
    vrPass2FinalizeReplay = GetB(ini, L"VR", L"Pass2FinalizeReplay", vrPass2FinalizeReplay);
    vrPass2SafeOnA = GetF(ini, L"VR", L"Pass2SafeOnA", vrPass2SafeOnA);
    vrPass2KeepActionRequest = GetB(ini, L"VR", L"Pass2KeepActionRequest", vrPass2KeepActionRequest);
    vrPass2ActionButtonUpdate = GetB(ini, L"VR", L"Pass2ActionButtonUpdate", vrPass2ActionButtonUpdate);
    vrPass2RepeatPressGuard = GetB(ini, L"VR", L"Pass2RepeatPressGuard", vrPass2RepeatPressGuard);
    vrPass2EventsOnce = GetB(ini, L"VR", L"Pass2EventsOnce", vrPass2EventsOnce);
    vrPass2RegionReset = GetB(ini, L"VR", L"Pass2RegionReset", vrPass2RegionReset);
    vrPass2KeepScriptPrompts = GetB(ini, L"VR", L"Pass2KeepScriptPrompts", vrPass2KeepScriptPrompts);
    vrPass2RegionBank = GetB(ini, L"VR", L"Pass2RegionBank", vrPass2RegionBank);
    vrPass2WorldUpdate = GetB(ini, L"VR", L"Pass2WorldUpdate", vrPass2WorldUpdate);
    vrPass2FieldUpdate = GetB(ini, L"VR", L"Pass2FieldUpdate", vrPass2FieldUpdate);
    vrPass2TalkScripts = GetB(ini, L"VR", L"Pass2TalkScripts", vrPass2TalkScripts);
    vrPass2PromptsInPass1 = GetB(ini, L"VR", L"Pass2PromptsInPass1", vrPass2PromptsInPass1);
    // 0.7.0's key (false shipped = the update skipped in pass 2, which left doors, levers and chests dead; players
    // posted =true as the fix). Retired: the update runs in both passes whatever it says.
    retiredActionButtonsKey = !GetS(ini, L"VR", L"Pass2ActionButtons", "").empty();
    vrPass2Watch = GetB(ini, L"VR", L"Pass2Watch", vrPass2Watch);
    vrReportFinalCamera = GetB(ini, L"VR", L"ReportFinalCamera", vrReportFinalCamera);
    vrPass2Steps     = GetI(ini, L"VR", L"Pass2Steps", vrPass2Steps);
    vrPass2EatAsserts = GetB(ini, L"VR", L"Pass2EatAsserts", vrPass2EatAsserts);
    vrFadeGuard      = GetB(ini, L"VR", L"FadeGuard", vrFadeGuard);
    vrPresentLag     = GetI(ini, L"VR", L"PresentLag", vrPresentLag);
    vrGpuSync        = GetI(ini, L"VR", L"GpuSync", vrGpuSync);
    debugKeys        = GetB(ini, L"VR", L"DebugKeys", debugKeys);
    vrDebugPass2Pitch = GetF(ini, L"VR", L"DebugPass2Pitch", vrDebugPass2Pitch);

    hudMode         = GetS(ini, L"HUD", L"Mode", hudMode);
    hudTarget       = GetS(ini, L"HUD", L"Target", hudTarget);
    hudFirstDraw    = GetI(ini, L"HUD", L"FirstDraw", hudFirstDraw);
    hudProbe        = GetB(ini, L"HUD", L"Probe", hudProbe);
    hudLock         = GetS(ini, L"HUD", L"Lock", hudLock);
    hudDistance     = GetF(ini, L"HUD", L"Distance", hudDistance);
    hudWidth        = GetF(ini, L"HUD", L"Width", hudWidth);
    hudHeightOffset = GetF(ini, L"HUD", L"HeightOffset", hudHeightOffset);
    hudYawDeg       = GetF(ini, L"HUD", L"YawDeg", hudYawDeg);
    hudPitchDeg     = GetF(ini, L"HUD", L"PitchDeg", hudPitchDeg);
    hudOpacity      = GetF(ini, L"HUD", L"Opacity", hudOpacity);
    hudKey          = GetS(ini, L"HUD", L"Key", hudKey);
    hudRedirectWithoutVR = GetB(ini, L"HUD", L"RedirectWithoutVR", hudRedirectWithoutVR);
    hudMirrorPanel  = GetB(ini, L"HUD", L"MirrorPanel", hudMirrorPanel);
    hudFollowDeg    = GetF(ini, L"HUD", L"FollowDeg", hudFollowDeg);
    hudFollowRadius = GetF(ini, L"HUD", L"FollowRadius", hudFollowRadius);

    btnA = GetS(ini, L"Buttons", L"A", btnA); btnB = GetS(ini, L"Buttons", L"B", btnB);
    btnX = GetS(ini, L"Buttons", L"X", btnX); btnY = GetS(ini, L"Buttons", L"Y", btnY);
    btnLThumb = GetS(ini, L"Buttons", L"LeftStickClick", btnLThumb);
    btnRThumb = GetS(ini, L"Buttons", L"RightStickClick", btnRThumb);
    btnMenu   = GetS(ini, L"Buttons", L"Menu", btnMenu);
    btnLTrigger = GetS(ini, L"Buttons", L"LeftTrigger", btnLTrigger);
    btnRTrigger = GetS(ini, L"Buttons", L"RightTrigger", btnRTrigger);
    btnLGrip  = GetS(ini, L"Buttons", L"LeftGrip", btnLGrip);
    btnRGrip  = GetS(ini, L"Buttons", L"RightGrip", btnRGrip);
    triggerThreshold = GetF(ini, L"Buttons", L"TriggerThreshold", triggerThreshold);
    gripThreshold    = GetF(ini, L"Buttons", L"GripThreshold", gripThreshold);
    menuHoldForBack  = GetF(ini, L"Buttons", L"MenuHoldForBack", menuHoldForBack);
    menuStickChord   = GetB(ini, L"Buttons", L"MenuStickChord", menuStickChord);
    leftGripPlusStickIsDpad = GetB(ini, L"Buttons", L"LeftGripPlusStickIsDpad", leftGripPlusStickIsDpad);
    btnLeftPad  = GetS(ini, L"Buttons", L"LeftPad", btnLeftPad);
    btnRightPad = GetS(ini, L"Buttons", L"RightPad", btnRightPad);
    padForce    = GetF(ini, L"Buttons", L"PadForce", padForce);
    indexGripForce = GetF(ini, L"Buttons", L"IndexGripForce", indexGripForce);

    stickDeadzone = GetF(ini, L"Sticks", L"Deadzone", stickDeadzone);
    swapSticks    = GetB(ini, L"Sticks", L"Swap", swapSticks);
    rightStickSensitivity = GetF(ini, L"Sticks", L"RightSensitivity", rightStickSensitivity);
    stickGlitchFilter = GetB(ini, L"Sticks", L"GlitchFilter", stickGlitchFilter);
    stickGlitchSweepDegPerSec = GetF(ini, L"Sticks", L"GlitchSweepDegPerSec", stickGlitchSweepDegPerSec);
    stickGlitchRisePerSec = GetF(ini, L"Sticks", L"GlitchRisePerSec", stickGlitchRisePerSec);
    stickGlitchFallPerSec = GetF(ini, L"Sticks", L"GlitchFallPerSec", stickGlitchFallPerSec);

    gesturesEnabled  = GetB(ini, L"Gestures", L"Enabled", gesturesEnabled);
    lightAttackSpeed = GetF(ini, L"Gestures", L"LightAttackSpeed", lightAttackSpeed);
    heavyAttackSpeed = GetF(ini, L"Gestures", L"HeavyAttackSpeed", heavyAttackSpeed);
    leftSwingSpeed   = GetF(ini, L"Gestures", L"LeftSwingSpeed", leftSwingSpeed);
    lightAttackButton = GetS(ini, L"Gestures", L"LightAttackButton", lightAttackButton);
    heavyAttackButton = GetS(ini, L"Gestures", L"HeavyAttackButton", heavyAttackButton);
    leftSwingButton   = GetS(ini, L"Gestures", L"LeftSwingButton", leftSwingButton);
    gestureCooldown   = GetF(ini, L"Gestures", L"Cooldown", gestureCooldown);
    gesturePressDuration = GetF(ini, L"Gestures", L"PressDuration", gesturePressDuration);
    gestureRequiresGrip  = GetB(ini, L"Gestures", L"RequireGrip", gestureRequiresGrip);
    gestureHaptics       = GetB(ini, L"Gestures", L"Haptics", gestureHaptics);

    handRelativeMovement = GetB(ini, L"Movement", L"HandRelative", handRelativeMovement);
    moveForward = GetS(ini, L"Movement", L"Forward", handRelativeMovement ? std::string("hand") : moveForward);
    rightStick = GetS(ini, L"Movement", L"RightStick", rightStick);
    cameraTurnErvr  = GetB(ini, L"Movement", L"CameraTurnByErvr", cameraTurnErvr);
    turnSpeedDegPerSec = GetF(ini, L"Movement", L"TurnSpeed", turnSpeedDegPerSec);
    snapTurnDegrees = GetF(ini, L"Movement", L"SnapTurnDegrees", snapTurnDegrees);
    moveRelativeToCamera = GetB(ini, L"Movement", L"RelativeToCamera", moveRelativeToCamera);
    snapTurn        = GetB(ini, L"Movement", L"SnapTurn", snapTurn);
    snapTurnPulseSeconds  = GetF(ini, L"Movement", L"SnapTurnPulseSeconds", snapTurnPulseSeconds);
    snapTurnRepeatSeconds = GetF(ini, L"Movement", L"SnapTurnRepeatSeconds", snapTurnRepeatSeconds);

    rumbleToControllers = GetB(ini, L"Haptics", L"RumbleToControllers", rumbleToControllers);
    rumbleScale = GetF(ini, L"Haptics", L"RumbleScale", rumbleScale);
    bhapticsLevel    = GetI(ini, L"bHaptics", L"Level", bhapticsLevel);
    bhapticsCombat   = GetB(ini, L"bHaptics", L"Combat", bhapticsCombat);
    bhapticsDamage   = GetB(ini, L"bHaptics", L"Damage", bhapticsDamage);
    bhapticsMovement = GetB(ini, L"bHaptics", L"Movement", bhapticsMovement);
    bhapticsRumble   = GetB(ini, L"bHaptics", L"Rumble", bhapticsRumble);

    combatEnabled = GetB(ini, L"Combat", L"Enabled", combatEnabled);
    combatMode = GetS(ini, L"Combat", L"Mode", combatMode);
    swingOnSpeed = GetF(ini, L"Combat", L"SwingOnSpeed", swingOnSpeed);
    swingOffSpeed = GetF(ini, L"Combat", L"SwingOffSpeed", swingOffSpeed);
    heavySwingSpeed = GetF(ini, L"Combat", L"HeavySwingSpeed", heavySwingSpeed);
    minHandSpeed = GetF(ini, L"Combat", L"MinHandSpeed", minHandSpeed);
    weaponReachRight = GetF(ini, L"Combat", L"WeaponReachRight", weaponReachRight);
    weaponReachLeft = GetF(ini, L"Combat", L"WeaponReachLeft", weaponReachLeft);
    weaponGeometry = GetS(ini, L"Combat", L"WeaponGeometry", weaponGeometry);
    kineticRefReach = GetF(ini, L"Combat", L"KineticRefReach", kineticRefReach);
    swingArmWindow = GetF(ini, L"Combat", L"ArmWindow", swingArmWindow);
    swingMaxSeconds = GetF(ini, L"Combat", L"MaxSwingSeconds", swingMaxSeconds);
    swingCooldown = GetF(ini, L"Combat", L"Cooldown", swingCooldown);
    combatLeftHand = GetB(ini, L"Combat", L"LeftHand", combatLeftHand);
    combatRequireStamina = GetB(ini, L"Combat", L"RequireStamina", combatRequireStamina);
    combatMinStamina = GetI(ini, L"Combat", L"MinStamina", combatMinStamina);
    lightJudgeId = GetI(ini, L"Combat", L"LightJudgeId", lightJudgeId);
    heavyJudgeId = GetI(ini, L"Combat", L"HeavyJudgeId", heavyJudgeId);
    leftJudgeId = GetI(ini, L"Combat", L"LeftJudgeId", leftJudgeId);
    combatLearn = GetB(ini, L"Combat", L"Learn", combatLearn);
    combatSaveLearned = GetB(ini, L"Combat", L"SaveLearned", combatSaveLearned);
    combatBlockAttackButtons = GetB(ini, L"Combat", L"BlockAttackButtons", combatBlockAttackButtons);
    combatAttackIndexRotate = GetI(ini, L"Combat", L"AttackIndexRotate", combatAttackIndexRotate);
    combatExtraStamina[0] = GetI(ini, L"Combat", L"ExtraStaminaLight", combatExtraStamina[0]);
    combatExtraStamina[1] = GetI(ini, L"Combat", L"ExtraStaminaHeavy", combatExtraStamina[1]);
    combatExtraStamina[2] = GetI(ini, L"Combat", L"ExtraStaminaLeft", combatExtraStamina[2]);
    combatSuppressAnimAttacks = GetB(ini, L"Combat", L"SuppressAnimAttacks", combatSuppressAnimAttacks);
    rideAttacks = GetS(ini, L"Combat", L"RideAttacks", rideAttacks);
    cheatSetAllStats = GetI(ini, L"Cheats", L"SetAllStats", cheatSetAllStats);
    cheatSetLevel = GetI(ini, L"Cheats", L"SetLevel", cheatSetLevel);
    cheatInfiniteStamina = GetB(ini, L"Cheats", L"InfiniteStamina", cheatInfiniteStamina);
    combatDebug = GetB(ini, L"Combat", L"Debug", combatDebug);
    combatMenuGate = GetB(ini, L"Combat", L"MenuGate", combatMenuGate);
    kineticEnabled = GetB(ini, L"Combat", L"Kinetic", kineticEnabled);
    kineticRefSpeed = GetF(ini, L"Combat", L"KineticRefSpeed", kineticRefSpeed);
    kineticArcRef = GetF(ini, L"Combat", L"KineticArc", kineticArcRef);
    kineticDamageScale = GetF(ini, L"Combat", L"KineticDamageScale", kineticDamageScale);
    kineticContinuous = GetB(ini, L"Combat", L"KineticContinuous", kineticContinuous);
    kineticContinuousMult = GetF(ini, L"Combat", L"KineticContinuousMult", kineticContinuousMult);
    kineticStaminaMode = GetS(ini, L"Combat", L"KineticStamina", kineticStaminaMode);
    kineticHitPause = GetF(ini, L"Combat", L"KineticHitPause", kineticHitPause);
    kineticHitStamina = GetI(ini, L"Combat", L"KineticHitStamina", kineticHitStamina);
    kineticMinMult = GetF(ini, L"Combat", L"KineticMinMult", kineticMinMult);
    kineticMaxMult = GetF(ini, L"Combat", L"KineticMaxMult", kineticMaxMult);
    kineticHeavyQuality = GetF(ini, L"Combat", L"KineticHeavyQuality", kineticHeavyQuality);
    kineticAccel = GetF(ini, L"Combat", L"KineticAccel", kineticAccel);
    kineticAccelWeight = GetF(ini, L"Combat", L"KineticAccelWeight", kineticAccelWeight);
    kineticInertia = GetB(ini, L"Combat", L"Inertia", kineticInertia);
    contactOnSpeed = Clamp(GetF(ini, L"Combat", L"ContactOnSpeed", contactOnSpeed), 0.1f, 10.f);
    contactOffSpeed = Clamp(GetF(ini, L"Combat", L"ContactOffSpeed", contactOffSpeed), 0.05f, contactOnSpeed * 0.9f);
    kineticSlices = GetB(ini, L"Combat", L"KineticSlices", kineticSlices);
    contactValleyFrac = Clamp(GetF(ini, L"Combat", L"ContactValley", contactValleyFrac), 0.f, 0.9f);
    contactSpentSeconds = Clamp(GetF(ini, L"Combat", L"ContactSpentSeconds", contactSpentSeconds), 0.1f, 10.f);
    contactDwellSeconds = Clamp(GetF(ini, L"Combat", L"ContactDwellSeconds", contactDwellSeconds), 0.02f, 1.f);
    contactMaxSeconds = Clamp(GetF(ini, L"Combat", L"ContactMaxSeconds", contactMaxSeconds), 0.f, 10.f);
    contactCooldownSeconds = Clamp(GetF(ini, L"Combat", L"ContactCooldownSeconds", contactCooldownSeconds), 0.f, 2.f);
    contactWeakTouch = Clamp(GetF(ini, L"Combat", L"ContactWeakTouch", contactWeakTouch), 0.f, 1.2f);
    contactRehitGain = Clamp(GetF(ini, L"Combat", L"ContactRehitGain", contactRehitGain), 0.f, 1.f);
    contactLiveMult = Clamp(GetF(ini, L"Combat", L"ContactLiveMult", contactLiveMult), 0.f, 1.2f);
    // Swings go live from 0.3 since 0.9.4. An installed ERVR.ini outlives updates and 0.9.3's shipped 0.5, so an ini
    // without the marker moves a 0.5 to 0.3 once and gets the marker: a 0.5 chosen after that stays, and so does any
    // other value.
    if (GetS(ini, L"Combat", L"ContactLiveDefault", "").empty() && GetFileAttributesW(ini) != INVALID_FILE_ATTRIBUTES) {
        if (contactLiveMult == 0.5f) {
            contactLiveMult = 0.3f;
            WritePrivateProfileStringW(L"Combat", L"ContactLiveMult", L"0.3", ini);
            contactLiveMoved = true;
        }
        WritePrivateProfileStringW(L"Combat", L"ContactLiveDefault", L"0.3", ini);
    }
    guardHaptics = GetB(ini, L"Combat", L"GuardHaptics", guardHaptics);
    hitHaptics = Clamp(GetF(ini, L"Combat", L"HitHaptics", hitHaptics), 0.f, 2.f);
    hitBiteSeconds = Clamp(GetF(ini, L"Combat", L"HitBiteSeconds", hitBiteSeconds), 0.f, 0.3f);
    hitBiteHold = Clamp(GetF(ini, L"Combat", L"HitBiteHold", hitBiteHold), 0.f, 1.f);
    inertiaAngAccel = GetF(ini, L"Combat", L"InertiaAngAccel", inertiaAngAccel);
    inertiaSpringHz = GetF(ini, L"Combat", L"InertiaSpringHz", inertiaSpringHz);
    inertiaComRef = GetF(ini, L"Combat", L"InertiaComRef", inertiaComRef);
    inertiaBrake = GetF(ini, L"Combat", L"InertiaBrake", inertiaBrake);
    inertiaTwoHandTorque = GetF(ini, L"Combat", L"InertiaTwoHandTorque", inertiaTwoHandTorque);
    twoHandAim = GetB(ini, L"Combat", L"TwoHandAim", twoHandAim);
    if (inertiaTwoHandTorque < 0.1f) inertiaTwoHandTorque = 0.1f;
    inertiaMaxLagAngle = GetF(ini, L"Combat", L"InertiaMaxLagAngle", inertiaMaxLagAngle);
    if (inertiaMaxLagAngle < 0.1f) inertiaMaxLagAngle = 0.1f; if (inertiaMaxLagAngle > 2.9f) inertiaMaxLagAngle = 2.9f;
    kineticArmPerWeight = GetF(ini, L"Combat", L"KineticArmPerWeight", kineticArmPerWeight);
    kineticStaminaScale = GetF(ini, L"Combat", L"KineticStaminaScale", kineticStaminaScale);
    kineticStaminaPerStrike = GetF(ini, L"Combat", L"KineticStaminaPerStrike", kineticStaminaPerStrike);
    kineticFatigueStart = GetF(ini, L"Combat", L"KineticFatigueStart", kineticFatigueStart);
    kineticFatigueFloor = GetF(ini, L"Combat", L"KineticFatigueFloor", kineticFatigueFloor);
    kineticPoiseScales = GetB(ini, L"Combat", L"KineticPoiseScales", kineticPoiseScales);
    kineticStaminaDamageScales = GetB(ini, L"Combat", L"KineticStaminaDamageScales", kineticStaminaDamageScales);
    combatEnemyWatch = GetB(ini, L"Combat", L"EnemyWatch", combatEnemyWatch);
    combatEnemyWatchRadius = GetF(ini, L"Combat", L"EnemyWatchRadius", combatEnemyWatchRadius);
    combatEnemyWatchOwnHits = GetB(ini, L"Combat", L"EnemyWatchOwnHits", combatEnemyWatchOwnHits);
    kineticAlignVariation = GetB(ini, L"Combat", L"KineticAlignVariation", kineticAlignVariation);
    kineticSwingBudget = GetF(ini, L"Combat", L"KineticSwingBudget", kineticSwingBudget);
    kineticFlinchFirstHitOnly = GetB(ini, L"Combat", L"KineticFlinchFirstHitOnly", kineticFlinchFirstHitOnly);
    kineticHitRadiusScale = GetF(ini, L"Combat", L"KineticHitRadiusScale", kineticHitRadiusScale);
    blockEnabled = GetB(ini, L"Combat", L"Block", blockEnabled);
    guardButton = GetS(ini, L"Combat", L"GuardButton", guardButton);
    shieldWepTypes = GetS(ini, L"Combat", L"ShieldWepTypes", shieldWepTypes);
    blockReleaseSeconds = GetF(ini, L"Combat", L"BlockReleaseSeconds", blockReleaseSeconds);
    blockMinCut = GetF(ini, L"Combat", L"BlockMinCut", blockMinCut);
    blockMinStability = GetF(ini, L"Combat", L"BlockMinStability", blockMinStability);
    shieldNormalPitchDeg = GetF(ini, L"Combat", L"ShieldNormalPitch", shieldNormalPitchDeg);
    shieldUpHeight = Clamp(GetF(ini, L"Combat", L"ShieldUpHeight", shieldUpHeight), -1.f, 0.3f);
    shieldUpForward = Clamp(GetF(ini, L"Combat", L"ShieldUpForward", shieldUpForward), -0.3f, 0.6f);
    deflectSpeed = GetF(ini, L"Combat", L"DeflectSpeed", deflectSpeed);
    blockImpactStamina = GetI(ini, L"Combat", L"BlockImpactStamina", blockImpactStamina);
    twoHandMode = GetS(ini, L"Combat", L"TwoHand", twoHandMode);
    twoHandModifierButton = GetS(ini, L"Combat", L"TwoHandModifierButton", twoHandModifierButton);
    twoHandChordLead = GetF(ini, L"Combat", L"TwoHandChordLead", twoHandChordLead);
    twoHandChordPress = GetF(ini, L"Combat", L"TwoHandChordPress", twoHandChordPress);
    twoHandChordTail = GetF(ini, L"Combat", L"TwoHandChordTail", twoHandChordTail);
    twoHandAxis = GetS(ini, L"Combat", L"TwoHandAxis", twoHandAxis);
    twoHandGrabRadius = GetF(ini, L"Combat", L"TwoHandGrabRadius", twoHandGrabRadius);
    twoHandGrabMin = GetF(ini, L"Combat", L"TwoHandGrabMin", twoHandGrabMin);
    twoHandGrabMax = GetF(ini, L"Combat", L"TwoHandGrabMax", twoHandGrabMax);
    twoHandPinHand = GetB(ini, L"Combat", L"TwoHandPinHand", twoHandPinHand);
    twoHandPinOrient = GetB(ini, L"Combat", L"TwoHandPinOrient", twoHandPinOrient);
    twoHandPinSideOffset = GetF(ini, L"Combat", L"TwoHandPinSideOffset", twoHandPinSideOffset);
    // 0.03 shipped from 2026-08-31 to 0.7.2 as a by-eye nudge for a pinned hand placed by its wrist. The palm itself
    // goes on the shaft now, where 0.03 would only move it 3 cm off: an ini still carrying exactly that reads 0.
    retiredPinSideOffset = std::fabs(twoHandPinSideOffset - 0.03f) < 1e-6f;
    if (retiredPinSideOffset) twoHandPinSideOffset = 0.f;
    twoHandLightJudgeId = GetI(ini, L"Combat", L"TwoHandLightJudgeId", twoHandLightJudgeId);
    twoHandHeavyJudgeId = GetI(ini, L"Combat", L"TwoHandHeavyJudgeId", twoHandHeavyJudgeId);
    twoHandSkill = GetS(ini, L"Combat", L"TwoHandSkill", twoHandSkill);
    twoHandSkillButton = GetS(ini, L"Combat", L"TwoHandSkillButton", twoHandSkillButton);
    skillButton = GetS(ini, L"Combat", L"SkillButton", skillButton);
    oneHandSkill = GetB(ini, L"Combat", L"OneHandSkill", oneHandSkill);
    skillPerHand = GetB(ini, L"Combat", L"SkillPerHand", skillPerHand);
    debugHideLeftArt = GetI(ini, L"Combat", L"DebugHideLeftArt", debugHideLeftArt);
    skillHoldSeconds = GetF(ini, L"Combat", L"SkillHoldSeconds", skillHoldSeconds);
    stanceSwings = GetB(ini, L"Combat", L"StanceSwings", stanceSwings);
    skillAim = GetS(ini, L"Combat", L"SkillAim", skillAim);
    swingAimMaxDeg = Clamp(GetF(ini, L"Combat", L"SwingAimMaxDeg", swingAimMaxDeg), 0.f, 180.f);
    // 45 shipped until 0.9.1: the swing aim leans left on a right-handed forehand and the outliers flew a full 45 deg
    // off (2026-11-14). An ini still carrying exactly that reads the new default.
    retiredSwingAimMaxDeg = std::fabs(swingAimMaxDeg - 45.f) < 1e-4f;
    if (retiredSwingAimMaxDeg) swingAimMaxDeg = 20.f;
    swingAimSnapDeg = Clamp(GetF(ini, L"Combat", L"SwingAimSnapDeg", swingAimSnapDeg), 0.f, 90.f);
    swingAimSnapRange = Clamp(GetF(ini, L"Combat", L"SwingAimSnapRange", swingAimSnapRange), 0.f, 60.f);
    stanceFollowUps = GetS(ini, L"Combat", L"StanceFollowUps", stanceFollowUps);
    if (stanceFollowUps != "replay" && stanceFollowUps != "game") stanceFollowUps = "replay";
    stanceWaveMaxDelay = Clamp(GetF(ini, L"Combat", L"StanceWaveMaxDelay", stanceWaveMaxDelay), 0.f, 1.f);
    if (skillAim != "swing" && skillAim != "head" && skillAim != "hand") skillAim = "swing";
    stanceHoldAnimation = GetB(ini, L"Combat", L"StanceHoldAnimation", stanceHoldAnimation);
    skillProjectileFromBlade = GetB(ini, L"Combat", L"SkillProjectileFromBlade", skillProjectileFromBlade);
    skillProjectileBladePoint = Clamp(GetF(ini, L"Combat", L"SkillProjectileBladePoint", skillProjectileBladePoint), 0.f, 1.f);
    criticals = GetS(ini, L"Combat", L"Criticals", criticals);
    // 0.7.5's "hold 1 s to relearn" is the held skill now (SkillHoldSeconds).
    retiredRelearnHold = !GetS(ini, L"Combat", L"TwoHandSkillRelearnHold", "").empty();
    skillReplayEvents = GetS(ini, L"Combat", L"SkillReplayEvents", skillReplayEvents);
    skillRecordSeconds = GetF(ini, L"Combat", L"SkillRecordSeconds", skillRecordSeconds);
    skillSwingWindow = GetF(ini, L"Combat", L"SkillSwingWindow", skillSwingWindow);
    skillChargeFp = GetB(ini, L"Combat", L"SkillChargeFP", skillChargeFp);
    castAim = GetB(ini, L"Combat", L"CastAim", castAim);
    castAimHand = GetS(ini, L"Combat", L"CastAimHand", castAimHand);
    castAimSeconds = GetF(ini, L"Combat", L"CastAimSeconds", castAimSeconds);
    castAimAxis = GetS(ini, L"Combat", L"CastAimAxis", castAimAxis);
    castAimPitchOffsetDeg = GetF(ini, L"Combat", L"CastAimPitchOffsetDeg", castAimPitchOffsetDeg);
    castAimTurnBody = GetB(ini, L"Combat", L"CastAimTurnBody", castAimTurnBody);
    castAimLimitDeg = GetF(ini, L"Combat", L"CastAimLimitDeg", castAimLimitDeg);
    castAimForceLock = GetB(ini, L"Combat", L"CastAimForceLock", castAimForceLock);
    castAimWeaponTypes = GetS(ini, L"Combat", L"CastAimWeaponTypes", castAimWeaponTypes);

    wheelEnabled       = GetB(ini, L"WeaponWheel", L"Enabled", wheelEnabled);
    wheelHands         = GetS(ini, L"WeaponWheel", L"Hands", wheelHands);
    wheelHoldSeconds   = GetF(ini, L"WeaponWheel", L"HoldSeconds", wheelHoldSeconds);
    wheelStillSpeed    = GetF(ini, L"WeaponWheel", L"StillSpeed", wheelStillSpeed);
    wheelSize          = GetF(ini, L"WeaponWheel", L"Size", wheelSize);
    wheelDeadZone      = GetF(ini, L"WeaponWheel", L"DeadZone", wheelDeadZone);
    wheelOpacity       = GetF(ini, L"WeaponWheel", L"Opacity", wheelOpacity);
    wheelHaptics       = GetB(ini, L"WeaponWheel", L"Haptics", wheelHaptics);
    wheelSwitchTimeout = GetF(ini, L"WeaponWheel", L"SwitchTimeout", wheelSwitchTimeout);
    wheelSwitch        = GetS(ini, L"WeaponWheel", L"Switch", wheelSwitch);

    beltEnabled        = GetB(ini, L"Belt", L"Enabled", beltEnabled);
    beltHands          = GetS(ini, L"Belt", L"Hands", beltHands);
    beltUseButton      = GetS(ini, L"Belt", L"UseButton", beltUseButton);
    beltDrop           = GetF(ini, L"Belt", L"Drop", beltDrop);
    beltRadius         = GetF(ini, L"Belt", L"Radius", beltRadius);
    beltAngles         = GetS(ini, L"Belt", L"Angles", beltAngles);
    beltSize           = GetF(ini, L"Belt", L"Size", beltSize);
    beltGrabRadius     = GetF(ini, L"Belt", L"GrabRadius", beltGrabRadius);
    beltFollowDeg      = GetF(ini, L"Belt", L"FollowDegrees", beltFollowDeg);
    beltOpacity        = GetF(ini, L"Belt", L"Opacity", beltOpacity);
    bodyEyeHeightMm       = GetI(ini, L"Body", L"EyeHeightMm", bodyEyeHeightMm);
    bodyArmLengthMm       = GetI(ini, L"Body", L"ArmLengthMm", bodyArmLengthMm);
    bodyCalibrationPrompt = GetB(ini, L"Body", L"CalibrationPrompt", bodyCalibrationPrompt);
    bodyFitArms           = GetB(ini, L"Body", L"FitArms", bodyFitArms);
    bodyFitBelt           = GetB(ini, L"Body", L"FitBelt", bodyFitBelt);
    beltHaptics        = GetB(ini, L"Belt", L"Haptics", beltHaptics);
    beltPouchButton    = GetS(ini, L"Belt", L"PouchButton", beltPouchButton);
    beltDirections     = GetS(ini, L"Belt", L"Directions", beltDirections);
    beltChordLead      = GetF(ini, L"Belt", L"ChordLead", beltChordLead);
    beltChordPress     = GetF(ini, L"Belt", L"ChordPress", beltChordPress);
    beltChordTail      = GetF(ini, L"Belt", L"ChordTail", beltChordTail);

    settingsTab        = GetB(ini, L"SettingsTab", L"Enabled", settingsTab);
    settingsTabIcon    = GetI(ini, L"SettingsTab", L"Icon", settingsTabIcon);

    fpEnabled = GetB(ini, L"FirstPerson", L"Enabled", fpEnabled);
    fpEyeHeight = GetF(ini, L"FirstPerson", L"EyeHeight", fpEyeHeight);
    fpCameraAnchor = GetS(ini, L"FirstPerson", L"CameraAnchor", fpCameraAnchor);
    fpCameraAnchorSmoothing = GetF(ini, L"FirstPerson", L"CameraAnchorSmoothing", fpCameraAnchorSmoothing);
    fpCameraBob = GetF(ini, L"FirstPerson", L"CameraBob", fpCameraBob);
    locomotion = GetS(ini, L"Locomotion", L"Mode", locomotion);
    locoRunSpeed = GetF(ini, L"Locomotion", L"RunSpeed", locoRunSpeed);
    locoSprintSpeed = GetF(ini, L"Locomotion", L"SprintSpeed", locoSprintSpeed);
    locoFeedStick = GetB(ini, L"Locomotion", L"FeedStick", locoFeedStick);
    fpCameraMode = GetS(ini, L"FirstPerson", L"CameraMode", fpCameraMode);
    fpCameraRotation = GetS(ini, L"FirstPerson", L"CameraRotation", fpCameraRotation);
    fpCameraYawSource = GetS(ini, L"FirstPerson", L"CameraYawSource", fpCameraYawSource);
    fpOwnChrCam = GetB(ini, L"FirstPerson", L"OwnChrCam", fpOwnChrCam);
    fpRecenter = GetB(ini, L"FirstPerson", L"Recenter", fpRecenter);
    fpRecenterSeconds = GetF(ini, L"FirstPerson", L"RecenterSeconds", fpRecenterSeconds);
    fpRecenterMaxRadius = GetF(ini, L"FirstPerson", L"RecenterMaxRadius", fpRecenterMaxRadius);
    fpRecenterSnapRadius = GetF(ini, L"FirstPerson", L"RecenterSnapRadius", fpRecenterSnapRadius);
    fpRecenterHeight = GetB(ini, L"FirstPerson", L"RecenterHeight", fpRecenterHeight);
    fpFaceCamera = GetB(ini, L"FirstPerson", L"FaceCamera", fpFaceCamera);
    fpPoseMode = GetS(ini, L"FirstPerson", L"PoseMode", fpPoseMode);
    {   // "auto" resolves against PoseMode on every (re)load so hot-editing PoseMode keeps them consistent
        std::string fcm = GetS(ini, L"FirstPerson", L"FaceCameraMode", "auto");
        fpFaceCameraMode = (fcm == "auto") ? (fpPoseMode == "vr" ? std::string("strafe") : std::string("lock")) : fcm;
    }
    fpLockTargetDistance = GetF(ini, L"FirstPerson", L"LockTargetDistance", fpLockTargetDistance);
    fpArmRootSource = GetS(ini, L"FirstPerson", L"ArmRootSource", fpArmRootSource);
    fpPinBodyFacing = GetB(ini, L"FirstPerson", L"PinBodyFacing", fpPinBodyFacing);
    dodgeFollowsStick = GetB(ini, L"FirstPerson", L"DodgeFollowsStick", dodgeFollowsStick);
    fpPoseAfterHavok = GetB(ini, L"FirstPerson", L"PoseAfterHavok", fpPoseAfterHavok);
    fpLatchVRPerFrame = GetB(ini, L"FirstPerson", L"LatchVRPerFrame", fpLatchVRPerFrame);
    fpCameraFinalWrite = GetB(ini, L"FirstPerson", L"CameraFinalWrite", fpCameraFinalWrite);
    fpCameraAfterModelPos = GetB(ini, L"FirstPerson", L"CameraAfterModelPos", fpCameraAfterModelPos);
    fpArmSolveEveryCall = GetB(ini, L"FirstPerson", L"ArmSolveEveryCall", fpArmSolveEveryCall);
    fpHideHead = GetB(ini, L"FirstPerson", L"HideHead", fpHideHead);
    fpHideSheathed = GetB(ini, L"FirstPerson", L"HideSheathedWeapons", fpHideSheathed);
    fpNearDither = GetF(ini, L"FirstPerson", L"NearDither", fpNearDither);
    fpWriteAim = GetB(ini, L"FirstPerson", L"WriteAim", fpWriteAim);
    handTracking = GetB(ini, L"FirstPerson", L"HandTracking", handTracking);
    handOrigin = GetS(ini, L"FirstPerson", L"HandOrigin", handOrigin);
    handBackOffset = GetF(ini, L"FirstPerson", L"HandBackOffset", handBackOffset);
    handRotOffX = GetF(ini, L"FirstPerson", L"HandRotOffsetX", handRotOffX);
    handRotOffY = GetF(ini, L"FirstPerson", L"HandRotOffsetY", handRotOffY);
    handRotOffZ = GetF(ini, L"FirstPerson", L"HandRotOffsetZ", handRotOffZ);
    elbowPoleDown = GetF(ini, L"FirstPerson", L"ElbowPoleDown", elbowPoleDown);
    elbowPoleOut = GetF(ini, L"FirstPerson", L"ElbowPoleOut", elbowPoleOut);
    elbowPoleBack = GetF(ini, L"FirstPerson", L"ElbowPoleBack", elbowPoleBack);
    armStretch = GetF(ini, L"FirstPerson", L"ArmStretch", armStretch);
    handScale = GetF(ini, L"FirstPerson", L"HandScale", handScale);
    bodyYawSource = GetS(ini, L"FirstPerson", L"BodyYaw", bodyYawSource);
    bodyFacingOffsetDeg = GetF(ini, L"FirstPerson", L"BodyFacingOffsetDeg", bodyFacingOffsetDeg);
    bodyYawFollowSeconds = GetF(ini, L"FirstPerson", L"BodyYawFollowSeconds", bodyYawFollowSeconds);
    bodyYawDeadzoneDeg = GetF(ini, L"FirstPerson", L"BodyYawDeadzoneDeg", bodyYawDeadzoneDeg);
    rideFreeLookDeg = Clamp(GetF(ini, L"FirstPerson", L"RideFreeLookDeg", rideFreeLookDeg), -1.f, 170.f);
    rideTurnsWithHead = GetB(ini, L"FirstPerson", L"RideTurnsWithHead", rideTurnsWithHead);
    rideCameraSmoothing = Clamp(GetF(ini, L"FirstPerson", L"RideCameraSmoothing", rideCameraSmoothing), 0.f, 2.f);
    rideCameraMaxDeviation = Clamp(GetF(ini, L"FirstPerson", L"RideCameraMaxDeviation", rideCameraMaxDeviation), 0.f, 0.5f);
    torsoFaceCamera = GetB(ini, L"FirstPerson", L"TorsoFaceCamera", torsoFaceCamera);
    bodyFollowsHead = GetB(ini, L"FirstPerson", L"BodyFollowsHead", bodyFollowsHead);
    bodyAnchor = GetS(ini, L"FirstPerson", L"BodyAnchor", bodyAnchor);
    bodyRotateToHead = GetB(ini, L"FirstPerson", L"BodyRotate", bodyRotateToHead);
    bodyFollowMaxHorizontal = GetF(ini, L"FirstPerson", L"BodyFollowMaxHorizontal", bodyFollowMaxHorizontal);
    bodyFollowMaxDown = GetF(ini, L"FirstPerson", L"BodyFollowMaxDown", bodyFollowMaxDown);
    bodyFollowMaxUp = GetF(ini, L"FirstPerson", L"BodyFollowMaxUp", bodyFollowMaxUp);
    bodyBackOffset = GetF(ini, L"FirstPerson", L"BodyBackOffset", bodyBackOffset);
    boneTorso = GetS(ini, L"FirstPerson", L"BoneTorso", boneTorso);
    boneHead = GetS(ini, L"FirstPerson", L"BoneHead", boneHead);
    boneLUpperArm = GetS(ini, L"FirstPerson", L"BoneLeftUpperArm", boneLUpperArm);
    boneLForearm = GetS(ini, L"FirstPerson", L"BoneLeftForearm", boneLForearm);
    boneLHand = GetS(ini, L"FirstPerson", L"BoneLeftHand", boneLHand);
    boneRUpperArm = GetS(ini, L"FirstPerson", L"BoneRightUpperArm", boneRUpperArm);
    boneRForearm = GetS(ini, L"FirstPerson", L"BoneRightForearm", boneRForearm);
    boneRHand = GetS(ini, L"FirstPerson", L"BoneRightHand", boneRHand);
    dumpSkeleton = GetB(ini, L"FirstPerson", L"DumpSkeleton", dumpSkeleton);
    fpPoseScan = GetB(ini, L"FirstPerson", L"PoseWriterScan", fpPoseScan);
    fpDebug = GetB(ini, L"FirstPerson", L"Debug", fpDebug);
    fpForceFovDeg = GetF(ini, L"FirstPerson", L"ForceFovDeg", fpForceFovDeg);
    fpForcePitchDeg = GetF(ini, L"FirstPerson", L"ForcePitchDeg", fpForcePitchDeg);
    fpForceRollDeg  = GetF(ini, L"FirstPerson", L"ForceRollDeg", fpForceRollDeg);

    menuNavEnabled = GetB(ini, L"MenuNav", L"Enabled", menuNavEnabled);
    menuNavTitleDpad = GetB(ini, L"MenuNav", L"TitleDpad", GetB(ini, L"MenuNav", L"TitleVerticalDpad", menuNavTitleDpad));
    menuNavThreshold = GetF(ini, L"MenuNav", L"Threshold", menuNavThreshold);
    menuNavFollowStart = GetB(ini, L"MenuNav", L"FollowStartButton", menuNavFollowStart);
    menuNavToggleHold = GetF(ini, L"MenuNav", L"ToggleHold", menuNavToggleHold);
    menuNavHaptics = GetB(ini, L"MenuNav", L"Haptics", menuNavHaptics);
    menuSource = GetS(ini, L"MenuNav", L"Source", menuSource);
    menuAob =GetS(ini, L"MenuNav", L"MenuAOB", menuAob);
    menuAobOffset = GetI(ini, L"MenuNav", L"MenuAOBOffset", menuAobOffset);
    menuAobInstrLen = GetI(ini, L"MenuNav", L"MenuAOBInstrLen", menuAobInstrLen);
    menuChain = GetS(ini, L"MenuNav", L"MenuChain", menuChain);
    menuScan = GetB(ini, L"MenuNav", L"Scan", menuScan);
    menuScanSize = GetI(ini, L"MenuNav", L"ScanSize", menuScanSize);

    handAimEnabled = GetB(ini, L"Experimental", L"HandAim", handAimEnabled);
    cameraAob      = GetS(ini, L"Experimental", L"CameraAOB", cameraAob);
    cameraAobOffset = GetI(ini, L"Experimental", L"CameraAOBOffset", cameraAobOffset);
    cameraAobInstrLen = GetI(ini, L"Experimental", L"CameraAOBInstrLen", cameraAobInstrLen);
    cameraChain    = GetS(ini, L"Experimental", L"CameraChain", cameraChain);
    cameraYawOffset   = GetI(ini, L"Experimental", L"CameraYawOffset", cameraYawOffset);
    cameraPitchOffset = GetI(ini, L"Experimental", L"CameraPitchOffset", cameraPitchOffset);
    handAimStrength = GetF(ini, L"Experimental", L"HandAimStrength", handAimStrength);
    patchFpsTarget = GetI(ini, L"Patches", L"FpsTarget", patchFpsTarget);
    patchDpiAware  = GetB(ini, L"Patches", L"DpiAware", patchDpiAware);

    camWatch        = GetB(ini, L"Experimental", L"CamWatch", camWatch);
    camWatchDelay   = GetF(ini, L"Experimental", L"CamWatchDelay", camWatchDelay);
    camWatchSeconds = GetF(ini, L"Experimental", L"CamWatchSeconds", camWatchSeconds);
    camWatchDt      = GetB(ini, L"Experimental", L"CamWatchDt", camWatchDt);
    camWatchIgt     = GetB(ini, L"Experimental", L"CamWatchIgt", camWatchIgt);
    camWatchDst     = GetB(ini, L"Experimental", L"CamWatchDst", camWatchDst);
    camWatchAbm     = GetB(ini, L"Experimental", L"CamWatchAbm", camWatchAbm);
    camWatchRider   = GetB(ini, L"Experimental", L"CamWatchRider", camWatchRider);
    igtTrace        = GetB(ini, L"Experimental", L"IgtTrace", igtTrace);
    m2TaskProbe    = GetB(ini, L"Experimental", L"TaskProbe", m2TaskProbe);
    m2ForcePass2   = GetB(ini, L"Experimental", L"ForcePass2", m2ForcePass2);
    testScriptPrompt = GetI(ini, L"Experimental", L"TestScriptPrompt", testScriptPrompt);
    m2KillPlayerAfter = GetI(ini, L"Experimental", L"KillPlayerAfter", m2KillPlayerAfter);
    m2Pass2NoGuards = GetB(ini, L"Experimental", L"Pass2NoGuards", m2Pass2NoGuards);
    m2Pass2NoDeadGuard = GetB(ini, L"Experimental", L"Pass2NoDeadGuard", m2Pass2NoDeadGuard);
    taskRegisterTest  = GetB(ini, L"Experimental", L"TaskRegisterTest", taskRegisterTest);
    profileGroups     = GetB(ini, L"Experimental", L"ProfileGroups", profileGroups);
    profileSample     = GetB(ini, L"Experimental", L"ProfileSample", profileSample);
    replayCensus      = GetB(ini, L"Experimental", L"ReplayCensus", replayCensus);
    replayPassLogSeconds = GetI(ini, L"Experimental", L"ReplayPassLogSeconds", replayPassLogSeconds);
    replayReconstructionLive = GetB(ini, L"Experimental", L"ReplayReconstructionLive", false);
    replayStereo      = GetI(ini, L"Experimental", L"ReplayStereo", replayStereo);
    replayEyeOffset   = GetF(ini, L"Experimental", L"ReplayEyeOffset", replayEyeOffset);
    replayMatrixCensus = GetF(ini, L"Experimental", L"ReplayMatrixCensus", replayMatrixCensus);
    replayBenchPlan   = GetF(ini, L"Experimental", L"ReplayBenchPlan", replayBenchPlan);
    replayDepthCensus = GetF(ini, L"Experimental", L"ReplayDepthCensus", replayDepthCensus);
    replayBenchCapture = GetF(ini, L"Experimental", L"ReplayBenchCapture", replayBenchCapture);
    replaySkipShadowMap = GetB(ini, L"Experimental", L"ReplaySkipShadowMap", replaySkipShadowMap);
    replayTwice = GetB(ini, L"Experimental", L"ReplayTwice", replayTwice);
    replayRulesOff = GetI(ini, L"Experimental", L"ReplayRulesOff", replayRulesOff);
    replayFoldGain = GetF(ini, L"Experimental", L"ReplayFoldGain", replayFoldGain);
    replayPosSizesOff = GetI(ini, L"Experimental", L"ReplayPosSizesOff", replayPosSizesOff);
    taskQueueProbe   = GetB(ini, L"Experimental", L"TaskQueueProbe", taskQueueProbe);
    taskDumpLists     = GetB(ini, L"Experimental", L"TaskDumpLists", taskDumpLists);
    taskDoublePumpTest = GetB(ini, L"Experimental", L"TaskDoublePumpTest", taskDoublePumpTest);
    taskContentProbe   = GetB(ini, L"Experimental", L"TaskContentProbe", taskContentProbe);
    taskToggle        = GetS(ini, L"Experimental", L"TaskToggle", taskToggle);
    taskToggleDelay   = GetF(ini, L"Experimental", L"TaskToggleDelay", taskToggleDelay);
    taskToggleSeconds = GetF(ini, L"Experimental", L"TaskToggleSeconds", taskToggleSeconds);
    taskToggleCycles  = GetI(ini, L"Experimental", L"TaskToggleCycles", taskToggleCycles);
    taskToggleMode    = GetS(ini, L"Experimental", L"TaskToggleMode", taskToggleMode);
    autoPilotSeconds = GetI(ini, L"Experimental", L"AutoPilotSeconds", autoPilotSeconds);
    expDumpBackbufferAt = GetF(ini, L"Experimental", L"DumpBackbufferAt", expDumpBackbufferAt);
    autoPilotDelay   = GetF(ini, L"Experimental", L"AutoPilotDelay", autoPilotDelay);
    autoPilotPeriod  = GetF(ini, L"Experimental", L"AutoPilotPeriod", autoPilotPeriod);
    autoPilotButton  = GetS(ini, L"Experimental", L"AutoPilotButton", autoPilotButton);
    autoPilotWiggleSeconds = GetI(ini, L"Experimental", L"AutoPilotWiggleSeconds", autoPilotWiggleSeconds);
    autoPilotMenuSeconds = GetI(ini, L"Experimental", L"AutoPilotMenuSeconds", autoPilotMenuSeconds);
    autoPilotMenuPeriod  = GetF(ini, L"Experimental", L"AutoPilotMenuPeriod", autoPilotMenuPeriod);
    autoPilotMenuButton  = GetS(ini, L"Experimental", L"AutoPilotMenuButton", autoPilotMenuButton);
    autoPilotScript      = GetS(ini, L"Experimental", L"AutoPilotScript", autoPilotScript);
    debugProjectileYawDeg  = GetF(ini, L"Experimental", L"DebugProjectileYawDeg", debugProjectileYawDeg);
    debugProjectileRollDeg = GetF(ini, L"Experimental", L"DebugProjectileRollDeg", debugProjectileRollDeg);
    debugProjectileLift    = GetF(ini, L"Experimental", L"DebugProjectileLift", debugProjectileLift);
    rideFrameAnchor        = GetB(ini, L"Experimental", L"RideFrameAnchor", rideFrameAnchor);
    rideTiltExtrapolate    = GetB(ini, L"Experimental", L"RideTiltExtrapolate", rideTiltExtrapolate);
    rideDrawnMatrix        = GetB(ini, L"Experimental", L"RideDrawnMatrix", rideDrawnMatrix);
}

Config& Cfg() { return g_cfg; }

void ConfigLogNotes() {
    if (g_cfg.contactLiveMoved)
        LOGI("ERVR.ini: swings count from 30%% of a normal hit since 0.9.4, so [Combat] ContactLiveMult=0.5 is now 0.3 (set it back to 0.5 and it stays)");
    if (g_cfg.stereoModeMoved)
        LOGI("[config] [VR] StereoMode: full -> replay, once (single-frame stereo is the default from 0.9.0; ERVR.ini "
             "updated). The launcher's Options > View brings full stereo back, and it then stays.");
    if (!g_cfg.pass2KeepNote.empty())
        LOGI("[config] %s in ERVR.ini is an earlier ERVR's built-in value (game logic in the second eye's pass: doors, "
             "graces, co-op crashes): using ERVR's own. Delete the line to stop this note.",
             g_cfg.pass2KeepNote.c_str());
    if (g_cfg.retiredPinSideOffset)
        LOGI("[config] [Combat] TwoHandPinSideOffset=0.03 in ERVR.ini is the old shipped nudge for a two-handing hand "
             "placed by its wrist: the hand's palm goes on the shaft now, so it reads 0. Delete the line to stop this "
             "note; another value is used as written.");
    if (g_cfg.retiredActionButtonsKey)
        LOGI("[config] [VR] Pass2ActionButtons in ERVR.ini is 0.7.0's and no longer read: the action-button update "
             "runs in both passes again (doors, levers, chests), Pass2ActionButtonUpdate=false would skip it. Delete "
             "the line to stop this note.");
    if (g_cfg.retiredSwingAimMaxDeg)
        LOGI("[config] [Combat] SwingAimMaxDeg=45 in ERVR.ini is the old shipped limit: a swing-aimed projectile turns at "
             "most 20 deg from your view now (and snaps to an enemy near the swing's line, SwingAimSnapDeg). Delete the "
             "line to stop this note; another value is used as written.");
    if (g_cfg.retiredRelearnHold)
        LOGI("[config] [Combat] TwoHandSkillRelearnHold in ERVR.ini is no longer read: holding the skill trigger past "
             "SkillHoldSeconds (0.3 s) is the game's own skill, held for as long as you hold the trigger, and it is "
             "recorded again. Delete the line to stop this note.");
}
}
