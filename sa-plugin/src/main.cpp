// SanAnskateas: Skate 3 skating in GTA San Andreas, driven by the Skate 3
// Rust engine through skate_ffi.dll.
//
// Frame order (CGame::Process): pads update -> scripts -> [processScriptsEvent:
// we block the pad, step Skate and place CJ] -> CWorld::Process (physics,
// with CJ frozen) -> camera -> [gameProcessEvent: we re-place CJ so nothing
// the frame did can drift him] -> render.
#include "plugin.h"
#include "affine_interpolation.h"
#include "replay_world.h"
#include "CShadows.h"
#include "CPointLights.h"
#include "gesture_input.h"
#include "common.h"
#include "CAERadioTrackManager.h"
#include "CAudioEngine.h"
#include "CBulletTraces.h"
#include "CCamera.h"
#include "CCarCtrl.h"
#include "CClock.h"
#include "CClothes.h"
#include "CColPoint.h"
#include "CCutsceneMgr.h"
#include "CDraw.h"
#include "CEntryExitManager.h"
#include "CFont.h"
#include "CGame.h"
#include "CHud.h"
#include "CMenuManager.h"
#include "CPad.h"
#include "CSprite.h"
#include "CSprite2d.h"
#include "CBaseModelInfo.h"
#include "CColModel.h"
#include "CModelInfo.h"
#include "CAutomobile.h"
#include "CPlayerPed.h"
#include "CPools.h"
#include "CPopulation.h"
#include "CPtrNodeDoubleLink.h"
#include "CPtrNodeSingleLink.h"
#include "CRepeatSector.h"
#include "CSector.h"
#include "CStreaming.h"
#include "CTheScripts.h"
#include "CTimeCycle.h"
#include "CTimer.h"
#include "CAnimManager.h"
#include "CStats.h"
#include "CAnimBlendAssociation.h"
#include "CAnimBlendHierarchy.h"
#include "CAnimBlendAssocGroup.h"
#include "CAnimBlendSequence.h"
#include "CAnimBlendStaticAssociation.h"
#include "CAnimBlock.h"
#include "CVehicle.h"
#include "CWanted.h"
#include "CProjectileInfo.h"
#include "CWaterLevel.h"
#include "CWeaponEffects.h"
#include "CWeaponInfo.h"
#include "Fx_c.h"
#include "FxManager_c.h"
#include "CLocalisation.h"
#include "CWeather.h"
#include "CWorld.h"
#include "eSurfaceType.h"

#include "capture.h"
#include "skate_api.h"
#include "buttons.h"
#include "drop_place.h"
#include "dropper.h"
#include "sound.h"
#include "settings_menu.h"
#include "stick_combo.h"
#include "test_script.h"

#include <Xinput.h>
#include <d3dcompiler.h> // replay clip effects: types only (d3dcompiler_47.dll is loaded when first wanted)
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <fstream>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>

using namespace plugin;

namespace {

constexpr float kPi = 3.14159265358979f;

// ---------------------------------------------------------------- logging

std::wstring g_dir; // folder holding this .asi
std::mutex g_logMutex;
FILE* g_log = nullptr;

void Log(const char* fmt, ...) {
    std::lock_guard lock(g_logMutex);
    if (!g_log) {
        g_log = _wfopen((g_dir + L"\\SanAnskateas.log").c_str(), L"w");
        if (!g_log) return;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    vfprintf(g_log, fmt, args);
    va_end(args);
    fputc('\n', g_log);
    fflush(g_log);
}

// Where Skate mode's frame time goes: every 10 s of skating, the frame rate
// and each part's milliseconds per frame (low-end PCs dropped to 50 fps).
struct Perf {
    // Gun and Hom are inside Rig (its held gun, Hall of Meat); the rest are separate.
    enum Part { Engine, World, Feedback, Rig, Board, Hud, Aim, Cars, Camera, Overlay, Gun, Hom, Parts };
    double ms[Parts] = {};
    double worst = 0.;   // longest frame (ms)
    long long last = 0;  // last frame's start (QPC)
    long long started = 0;
    int frames = 0, steps = 0, worlds = 0;
    static double Freq() {
        static double f = [] { LARGE_INTEGER q; QueryPerformanceFrequency(&q); return static_cast<double>(q.QuadPart) / 1000.; }();
        return f;
    }
    static long long Now() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }
    // Times what `f` does under `part` (only while skating).
    template <class F> void Time(Part part, F&& f) {
        long long t = Now();
        f();
        ms[part] += (Now() - t) / Freq();
    }
    void Frame(bool skating) {
        long long now = Now();
        if (!skating) {
            *this = Perf{};
            return;
        }
        if (last) worst = std::fmax(worst, (now - last) / Freq());
        else started = now;
        last = now;
        if (++frames < 2 || (now - started) / Freq() < 10000.) return;
        double secs = (now - started) / Freq() / 1000., n = frames - 1, ours = 0.;
        for (int p = 0; p < Gun; p++) ours += ms[p];
        Log("Perf (%.0f s skating): %.1f fps (worst frame %.1f ms); ours per frame %.2f ms: engine %.2f (%.2f steps), world %.2f (%d built), "
            "sounds/HUD %.2f, rig %.2f (held gun %.2f, Hall of Meat %.2f), board draw %.2f, HUD draw %.2f, aim/skitch %.2f, car hits %.2f, "
            "camera %.2f, X-ray/crosshair/menus %.2f",
            secs, n / secs, worst, ours / n, ms[Engine] / n, steps / n, ms[World] / n, worlds, ms[Feedback] / n, ms[Rig] / n, ms[Gun] / n,
            ms[Hom] / n, ms[Board] / n, ms[Hud] / n, ms[Aim] / n, ms[Cars] / n, ms[Camera] / n, ms[Overlay] / n);
        *this = Perf{};
        last = started = now;
        frames = 1;
    }
} g_perf;

std::string Utf8(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

// ----------------------------------------------------------------- config

struct Config {
    std::wstring assetsDir;  // the converted skate-data\assets folder
    int toggleKey = 'J';
    bool padToggle = true;   // L3 + R3 also gets on and off
    ULONGLONG comboWindowMs = 100; // how long a lone L3/R3 waits for the other stick
    float feetOffset = 1.0f; // a ped's position sits this far above its feet
    float floorSize = 400.f; // fallback floor when no collision is loaded, in metres
    float worldRadius = 60.f;       // San Andreas collision handed to Skate around the skater
    float worldRebuild = 20.f;      // rebuild once the skater gets this far from the last centre
    float worldRefresh = 4.f;       // and at least this often (s), so moved cars and objects update
    bool parkedCarsCollide = true;
    bool animate = true;     // CJ's skeleton follows the skater
    float rigFacing = NAN;   // turns CJ's model onto the skater's; NaN = measure it
    float elbowFollow = 0.5f;    // 0: CJ's elbows hang naturally, 1: point like the skater's
    float shoulderFollow = 0.5f; // 0: shoulders ride the chest, 1: move like the skater's
    std::string difficulty = "easy"; // Skate physics: easy, normal or hardcore (menu: Easy/Normal/Hard)
    bool lowCamera = false;    // Skate 3's Low ("OG") camera instead of High
    int trucks = 5;            // truck tightness, bar 1 (loosest) to kTruckBars (tightest)
    bool skateCamera = true;   // Skate 3's own camera while skating
    float cameraBlendIn = 0.5f, cameraBlendOut = 0.5f; // seconds
    float exitAirPitch = 15.f; // getting off mid-air tilts the game camera down this much
    bool carryMomentum = true; // CJ's velocity onto the board and back
    float hopSpeed = 2.5f;   // getting off on the ground faster than this (m/s) hops off
    float hopUp = 3.0f;      // upward speed of that hop (m/s)
    float boardBrightness = 0.45f; // the board's share of the game's lights, to match CJ
    std::wstring audioDir;     // Skate 3 sounds, SK8-FM songs and trick names, made by Setup
    bool sounds = true;        // skateboard sounds
    float soundVolume = 1.f;   // on top of the game's SFX volume
    bool hud = true;           // Skate 3's score HUD while skating
    bool radio = true;         // the radio plays while skating; LB + D-pad left/right changes it
    std::wstring radioStation; // the last one picked: sk8fm, off, or a GTA station number
    std::wstring objectsDir;   // the object dropper's objects, made by Setup
    bool trafficBumps = false; // cars and pedestrians bump into dropped objects
    bool saveObjects = false;  // placed objects stay put and are kept with each save (a file of ours beside it)
    int buttonStyle = 0;       // button icons: 0 auto (found at boot), 1 Xbox, 2 PlayStation
    int lockOn = 0;            // aiming on the board: 0 auto (re-locks when the crosshair rests on someone), 1 manual (only when RB is pressed)
    bool goofy = false;        // Skate 3's stance: regular (left foot forward, the default) or goofy (right)
    int posture = 0;           // pause-menu Pose: Stiff, Slouch, Buff
} g_cfg;

float IniFloat(const wchar_t* ini, const wchar_t* key, float fallback) {
    wchar_t buf[64];
    GetPrivateProfileStringW(L"Skate", key, L"", buf, 64, ini);
    wchar_t* end = nullptr;
    float v = wcstof(buf, &end);
    return end != buf && std::isfinite(v) ? v : fallback;
}

void LoadConfig() {
    std::wstring ini = g_dir + L"\\SanAnskateas.ini";
    wchar_t buf[MAX_PATH];
    GetPrivateProfileStringW(L"Skate", L"AssetsDir", L"SanAnskateas\\skate-data\\assets", buf, MAX_PATH, ini.c_str());
    g_cfg.assetsDir = buf;
    if (g_cfg.assetsDir.size() < 2 || g_cfg.assetsDir[1] != L':') {
        g_cfg.assetsDir = g_dir + L"\\" + g_cfg.assetsDir; // relative to the game folder
    }
    g_cfg.toggleKey = GetPrivateProfileIntW(L"Skate", L"ToggleKey", 'J', ini.c_str());
    g_cfg.padToggle = GetPrivateProfileIntW(L"Skate", L"PadToggle", 1, ini.c_str()) != 0;
    float window = IniFloat(ini.c_str(), L"ComboWindow", 0.1f);
    g_cfg.comboWindowMs = static_cast<ULONGLONG>(std::fmin(std::fmax(window, 0.f), 2.f) * 1000.f);
    g_cfg.feetOffset = IniFloat(ini.c_str(), L"FeetOffset", 1.0f);
    GetPrivateProfileStringW(L"Skate", L"Difficulty", L"easy", buf, MAX_PATH, ini.c_str());
    g_cfg.difficulty = Utf8(buf);
    if (g_cfg.difficulty == "hard") g_cfg.difficulty = "hardcore";
    if (g_cfg.difficulty != "easy" && g_cfg.difficulty != "normal" && g_cfg.difficulty != "hardcore") g_cfg.difficulty = "easy";
    GetPrivateProfileStringW(L"Skate", L"Camera", L"high", buf, MAX_PATH, ini.c_str());
    g_cfg.lowCamera = _wcsicmp(buf, L"low") == 0;
    g_cfg.trucks = std::min(std::max(static_cast<int>(GetPrivateProfileIntW(L"Skate", L"Trucks", 5, ini.c_str())), 1), 10);
    g_cfg.skateCamera = GetPrivateProfileIntW(L"Skate", L"SkateCamera", 1, ini.c_str()) != 0;
    g_cfg.cameraBlendIn = std::fmax(IniFloat(ini.c_str(), L"CameraBlendIn", 0.5f), 0.f);
    g_cfg.cameraBlendOut = std::fmax(IniFloat(ini.c_str(), L"CameraBlendOut", 0.5f), 0.f);
    g_cfg.exitAirPitch = IniFloat(ini.c_str(), L"ExitAirCameraPitch", 15.f);
    g_cfg.carryMomentum = GetPrivateProfileIntW(L"Skate", L"CarryMomentum", 1, ini.c_str()) != 0;
    g_cfg.hopSpeed = IniFloat(ini.c_str(), L"DismountHopSpeed", 2.5f);
    g_cfg.hopUp = IniFloat(ini.c_str(), L"DismountHop", 3.0f);
    g_cfg.floorSize = IniFloat(ini.c_str(), L"TestFloorSize", 400.f);
    g_cfg.worldRadius = std::fmin(std::fmax(IniFloat(ini.c_str(), L"CollisionRadius", 60.f), 25.f), 150.f);
    g_cfg.worldRebuild = std::fmin(std::fmax(IniFloat(ini.c_str(), L"CollisionRebuildDistance", 20.f), 5.f), g_cfg.worldRadius * 0.5f);
    g_cfg.worldRefresh = std::fmax(IniFloat(ini.c_str(), L"CollisionRefreshSeconds", 4.f), 1.f);
    g_cfg.parkedCarsCollide = GetPrivateProfileIntW(L"Skate", L"ParkedCarsCollide", 1, ini.c_str()) != 0;
    g_cfg.animate = GetPrivateProfileIntW(L"Skate", L"AnimateCJ", 1, ini.c_str()) != 0;
    g_cfg.rigFacing = IniFloat(ini.c_str(), L"RigFacingDegrees", NAN) * kPi / 180.f; // "auto" stays NaN
    g_cfg.elbowFollow = IniFloat(ini.c_str(), L"ArmElbowFollow", 0.5f);
    g_cfg.shoulderFollow = IniFloat(ini.c_str(), L"ShoulderFollow", 0.5f);
    g_cfg.boardBrightness = std::fmax(0.f, IniFloat(ini.c_str(), L"BoardBrightness", 0.45f));
    GetPrivateProfileStringW(L"Skate", L"AudioDir", L"SanAnskateas\\skate-audio", buf, MAX_PATH, ini.c_str());
    g_cfg.audioDir = buf;
    if (g_cfg.audioDir.size() < 2 || g_cfg.audioDir[1] != L':') g_cfg.audioDir = g_dir + L"\\" + g_cfg.audioDir;
    g_cfg.sounds = GetPrivateProfileIntW(L"Skate", L"Sounds", 1, ini.c_str()) != 0;
    g_cfg.soundVolume = std::fmin(std::fmax(IniFloat(ini.c_str(), L"SoundVolume", 1.f), 0.f), 2.f);
    g_cfg.hud = GetPrivateProfileIntW(L"Skate", L"ScoreHud", 1, ini.c_str()) != 0;
    g_cfg.radio = GetPrivateProfileIntW(L"Skate", L"SkateRadio", 1, ini.c_str()) != 0;
    GetPrivateProfileStringW(L"Skate", L"RadioStation", L"sk8fm", buf, MAX_PATH, ini.c_str());
    g_cfg.radioStation = buf;
    GetPrivateProfileStringW(L"Skate", L"ObjectsDir", L"SanAnskateas\\skate-objects", buf, MAX_PATH, ini.c_str());
    g_cfg.objectsDir = buf;
    if (g_cfg.objectsDir.size() < 2 || g_cfg.objectsDir[1] != L':') g_cfg.objectsDir = g_dir + L"\\" + g_cfg.objectsDir;
    g_cfg.trafficBumps = GetPrivateProfileIntW(L"Skate", L"TrafficBumps", 0, ini.c_str()) != 0;
    g_cfg.saveObjects = GetPrivateProfileIntW(L"Skate", L"SaveObjects", 0, ini.c_str()) != 0;
    GetPrivateProfileStringW(L"Skate", L"ButtonIcons", L"auto", buf, MAX_PATH, ini.c_str());
    g_cfg.buttonStyle = _wcsicmp(buf, L"xbox") == 0 ? 1 : _wcsicmp(buf, L"playstation") == 0 ? 2 : 0;
    GetPrivateProfileStringW(L"Skate", L"AimLockOn", L"auto", buf, MAX_PATH, ini.c_str());
    g_cfg.lockOn = _wcsicmp(buf, L"manual") == 0 ? 1 : 0;
    GetPrivateProfileStringW(L"Skate", L"Stance", L"regular", buf, MAX_PATH, ini.c_str());
    g_cfg.goofy = _wcsicmp(buf, L"goofy") == 0;
    GetPrivateProfileStringW(L"Skate", L"Pose", L"stiff", buf, MAX_PATH, ini.c_str());
    g_cfg.posture = _wcsicmp(buf, L"slouch") == 0 ? 1 : _wcsicmp(buf, L"buff") == 0 ? 2 : 0;
}

// ---------------------------------------------------------- engine loading

enum class Load { NotStarted, Loading, Ready, Failed };
std::atomic<Load> g_load{Load::NotStarted};
SkateApi g_api;
SkSession* g_session = nullptr; // set by the loader before Ready; game thread only after
std::string g_loadError;        // set by the loader before Failed
dropper::Dropper g_dropper;     // the object dropper's objects (dropper.h)

// ------------------------------------------------------------ settings menu

// Options > SAN ANSKATEAS in GTA's pause menu (settings_menu.h): Skate 3's
// difficulty, its camera (High, or Low: the older games' "OG" camera), its
// truck tightness, and whether traffic bumps into dropped objects. They apply
// the moment they change and are kept in SanAnskateas.ini.
constexpr int kTruckBars = 10;
const char* const kDifficultyNames[] = {"EASY", "NORMAL", "HARD"};
const char* const kDifficultyKeys[] = {"easy", "normal", "hardcore"};
const char* const kCameraNames[] = {"HIGH", "LOW"};
const char* const kOffOnNames[] = {"OFF", "ON"};
const char* const kButtonNames[] = {"AUTO", "XBOX", "PLAYSTATION"};
// Aiming on the board: AUTO locks on by itself whenever the crosshair rests
// on someone; MANUAL only when RB is pressed (user 2026-10-10: auto re-lock
// "takes the fun off aiming manually").
const char* const kLockOnNames[] = {"AUTO", "MANUAL"};
// Skate 3's stance (its profile's "STANCE": "Regular stance leads with the
// left foot, goofy leads with the right"; user 2026-10-12, Regular by default).
const char* const kStanceNames[] = {"REGULAR", "GOOFY"};
const char* const kPostureNames[] = {"STIFF", "SLOUCH", "BUFF"};
const wchar_t* const kPostureKeys[] = {L"stiff", L"slouch", L"buff"};
// Placed objects kept with each save (user 2026-10-13: "Disabled" by default).
const char* const kDisabledEnabledNames[] = {"DISABLED", "ENABLED"};
settings_menu::Option g_menuOptions[] = {
    {"SKT_DIF", "DIFFICULTY", 3, false, kDifficultyNames, 0},
    {"SKT_CAM", "CAMERA", 2, false, kCameraNames, 0},
    {"SKT_TRK", "TRUCKS", kTruckBars, true, nullptr, 4},
    {"SKT_BMP", "TRAFFIC OBJECT COLLISION", 2, false, kOffOnNames, 0},
    {"SKT_BTN", "BUTTON ICONS", 3, false, kButtonNames, 0},
    {"SKT_LCK", "AIM LOCK-ON", 2, false, kLockOnNames, 0},
    {"SKT_STN", "STANCE", 2, false, kStanceNames, 0},
    {"SKT_SAV", "SAVE PLACED OBJECTS", 2, false, kDisabledEnabledNames, 0},
    {"SKT_PSE", "POSE", 3, false, kPostureNames, 0},
};

// Button icons (buttons.h): a Xbox or PlayStation look. Auto decides once:
// at game boot, or, with no controller then, when the first one connects;
// unplugging and reconnecting never swaps it. Picking Auto in the menu
// decides again then.
struct ButtonLook {
    bool decided = false;
    ULONGLONG nextTry = 0;
} g_look;

void UpdateButtonLook(bool redecide) {
    using buttons::Style;
    if (g_cfg.buttonStyle != 0) {
        buttons::g_style = g_cfg.buttonStyle == 2 ? Style::PlayStation : Style::Xbox;
        return;
    }
    if (redecide) g_look.decided = false, g_look.nextTry = 0;
    if (g_look.decided || GetTickCount64() < g_look.nextTry) return;
    g_look.nextTry = GetTickCount64() + 2000; // checking is cheap, but not every frame
    bool sony = buttons::SonyPadPresent(), xinput = false;
    for (DWORD i = 0; i < XUSER_MAX_COUNT && !sony && !xinput; i++) {
        XINPUT_STATE s{};
        xinput = XInputGetState(i, &s) == ERROR_SUCCESS;
    }
    buttons::g_style = sony ? Style::PlayStation : Style::Xbox;
    if (sony || xinput) {
        g_look.decided = true;
        Log("Button icons: %s (%s)", sony ? "PlayStation" : "Xbox", sony ? "a Sony controller is connected" : "an XInput controller is connected");
    }
}

// GTA's own prompts ("LB to enter", mission help) get their button icons
// from GInput (the pad mod), set by PlayStationButtons in GInputSA.ini. GInput
// reads its ini again whenever the game window gets focus and swaps its icons
// if that changed, so our choice goes into its ini, then the window gets a
// WM_SETFOCUS. GTA's focus handler asks for the pause menu, so that flag is
// put back. If the game isn't the focused window, GInput reads it on its own
// once it is. Auto with no controller found yet leaves GInput's ini alone.
void SyncGInputButtons() {
    static int synced = -1; // the PlayStationButtons value we last handed GInput
    if (g_cfg.buttonStyle == 0 && !g_look.decided) return;
    int want = buttons::g_style == buttons::Style::PlayStation ? 1 : 0;
    if (want == synced) return;
    synced = want;
    HMODULE ginput = GetModuleHandleW(L"GInputSA.asi");
    wchar_t path[MAX_PATH];
    DWORD n = ginput ? GetModuleFileNameW(ginput, path, MAX_PATH) : 0;
    if (n == 0 || n >= MAX_PATH) return;
    std::wstring ini(path);
    ini = ini.substr(0, ini.find_last_of(L"\\/") + 1) + L"GInputSA.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    if ((GetPrivateProfileIntW(L"GInput", L"PlayStationButtons", 0, ini.c_str()) != 0) == (want != 0)) return;
    WritePrivateProfileStringW(L"GInput", L"PlayStationButtons", want ? L"1" : L"0", ini.c_str());
    HWND window = RsGlobal.ps ? RsGlobal.ps->window : nullptr;
    bool focused = window && GetForegroundWindow() == window;
    if (focused) {
        auto& activateMenu = *reinterpret_cast<uint8_t*>(0xBA677B); // FrontEndMenuManager.m_bActivateMenuNextFrame
        uint8_t keep = activateMenu;
        SendMessageW(window, WM_SETFOCUS, 0, 0);
        activateMenu = keep;
    }
    Log("GInput button icons set to %s%s", want ? "PlayStation" : "Xbox", focused ? "" : " (when the game window gets focus)");
}
constexpr int kMenuOptions = sizeof(g_menuOptions) / sizeof(g_menuOptions[0]);
static_assert(kMenuOptions <= 10, "Pause page needs room for Back");

// Bar 1 is Skate 3's loosest trucks (0), the last its tightest (1).
float TruckTightness(int bar) { return static_cast<float>(bar - 1) / (kTruckBars - 1); }

bool SkatingNow(); // below
bool Check(int result, const char* what);

// The options into the engine (after it loads, and as they change). The
// stance only off the board (Skate 3 changes it in its profile, never
// mid-ride); Start() puts it in before each ride too.
void ApplySkateOptions() {
    if (!g_session) return;
    g_api.set_difficulty(g_session, g_cfg.difficulty.c_str());
    g_api.set_camera(g_session, g_cfg.lowCamera ? 1 : 0);
    g_api.set_trucks(g_session, TruckTightness(g_cfg.trucks));
    g_api.set_posture(g_session, g_cfg.posture + 1);
    if (!SkatingNow()) g_api.set_stance(g_session, g_cfg.goofy ? 1 : 0);
}

void SyncMenuOptions() {
    for (int i = 0; i < 3; i++) {
        if (g_cfg.difficulty == kDifficultyKeys[i]) g_menuOptions[0].value = i;
    }
    g_menuOptions[1].value = g_cfg.lowCamera ? 1 : 0;
    g_menuOptions[2].value = g_cfg.trucks - 1;
    g_menuOptions[3].value = g_cfg.trafficBumps ? 1 : 0;
    g_menuOptions[4].value = g_cfg.buttonStyle;
    g_menuOptions[5].value = g_cfg.lockOn;
    g_menuOptions[6].value = g_cfg.goofy ? 1 : 0;
    g_menuOptions[7].value = g_cfg.saveObjects ? 1 : 0;
    g_menuOptions[8].value = g_cfg.posture;
}

void OnMenuOption(int option, int value) {
    std::wstring ini = g_dir + L"\\SanAnskateas.ini";
    switch (option) {
    case 0:
        g_cfg.difficulty = kDifficultyKeys[value];
        WritePrivateProfileStringW(L"Skate", L"Difficulty", std::wstring(g_cfg.difficulty.begin(), g_cfg.difficulty.end()).c_str(), ini.c_str());
        break;
    case 1:
        g_cfg.lowCamera = value == 1;
        WritePrivateProfileStringW(L"Skate", L"Camera", g_cfg.lowCamera ? L"low" : L"high", ini.c_str());
        break;
    case 2:
        g_cfg.trucks = value + 1;
        WritePrivateProfileStringW(L"Skate", L"Trucks", std::to_wstring(g_cfg.trucks).c_str(), ini.c_str());
        break;
    case 3:
        g_cfg.trafficBumps = value == 1;
        g_dropper.trafficBumps = g_cfg.trafficBumps;
        WritePrivateProfileStringW(L"Skate", L"TrafficBumps", g_cfg.trafficBumps ? L"1" : L"0", ini.c_str());
        Log("Settings: traffic object collision %s (%zu placed objects switched)", g_cfg.trafficBumps ? "on" : "off",
            g_dropper.ApplyTrafficCollision());
        return;
    case 4:
        g_cfg.buttonStyle = value;
        WritePrivateProfileStringW(L"Skate", L"ButtonIcons", value == 1 ? L"xbox" : value == 2 ? L"playstation" : L"auto", ini.c_str());
        UpdateButtonLook(true);
        SyncGInputButtons();
        Log("Settings: button icons %s", kButtonNames[value]);
        return;
    case 5:
        g_cfg.lockOn = value;
        WritePrivateProfileStringW(L"Skate", L"AimLockOn", value == 1 ? L"manual" : L"auto", ini.c_str());
        Log("Settings: aim lock-on %s", kLockOnNames[value]);
        return;
    case 6:
        g_cfg.goofy = value == 1;
        WritePrivateProfileStringW(L"Skate", L"Stance", g_cfg.goofy ? L"goofy" : L"regular", ini.c_str());
        if (g_load.load(std::memory_order_acquire) == Load::Ready) ApplySkateOptions();
        Log("Settings: stance %s%s", kStanceNames[value], SkatingNow() ? " (from the next time he gets on the board)" : "");
        return;
    case 7:
        g_cfg.saveObjects = value == 1;
        g_dropper.keep = g_cfg.saveObjects;
        WritePrivateProfileStringW(L"Skate", L"SaveObjects", g_cfg.saveObjects ? L"1" : L"0", ini.c_str());
        Log("Settings: save placed objects %s", kDisabledEnabledNames[value]);
        return;
    case 8:
        g_cfg.posture = value;
        WritePrivateProfileStringW(L"Skate", L"Pose", kPostureKeys[value], ini.c_str());
        if (g_load.load(std::memory_order_acquire) == Load::Ready)
            Check(g_api.set_posture(g_session, value + 1), "sk_set_posture");
        Log("Settings: pose %s", kPostureNames[value]);
        return;
    default:
        return;
    }
    if (g_load.load(std::memory_order_acquire) == Load::Ready) ApplySkateOptions(); // else applied once it loads
    Log("Settings: difficulty %s, camera %s, trucks %d of %d", g_cfg.difficulty.c_str(), g_cfg.lowCamera ? "low" : "high", g_cfg.trucks,
        kTruckBars);
}

void LoadEngine() {
    ULONGLONG start = GetTickCount64();
    std::string assets = Utf8(g_cfg.assetsDir);
    Log("Loading the Skate engine from %s", assets.c_str());
    std::string error = g_api.Load(g_dir + L"\\SanAnskateas\\skate_ffi.dll");
    if (error.empty()) {
        // Far below the map; real collision is installed when skating starts.
        float placeholder[9] = {0, 0, -5000, 1, 0, -5000, 0, 1, -5000};
        Log("Skate physics difficulty: %s", g_cfg.difficulty.c_str());
        g_session = g_api.session_new_mode(assets.c_str(), placeholder, 1, nullptr, nullptr, 0, 1.0f,
                                           g_cfg.difficulty.c_str());
        if (!g_session) error = g_api.last_error();
        ApplySkateOptions();
    }
    if (!error.empty()) {
        Log("Skate engine failed to load: %s", error.c_str());
        g_loadError = error;
        g_load.store(Load::Failed, std::memory_order_release);
        return;
    }
    Log("Skate engine ready in %llu ms (step period %.4f s)", GetTickCount64() - start, g_api.period(g_session));
    g_load.store(Load::Ready, std::memory_order_release);
}

// ----------------------------------------------------------------- skating

struct Skate {
    bool active = false;
    CPlayerPed* ped = nullptr;
    bool savedDisableCollisionForce = false;
    bool savedDontApplySpeed = false;
    CVector placed;           // where we last put CJ
    CVector floorCentre;
    SkPose pose{};
    ULONGLONG nextStatsLog = 0;
    ULONGLONG padCheckAt = 0; // when to warn if Skate still sees no controller
    bool padChecked = false;
    ULONGLONG hitsFrom = 0;   // car hits are ignored until then (see CheckCarHits)
    int hits = 0;             // car hits so far
    ULONGLONG recoveredAt = 0; // last engine-error recovery (see RecoverEngine)
    // A car he's going over carries on under him until then (game time, ms).
    CVehicle* underCar = nullptr;
    CVector underSpeed;       // as m_vecMoveSpeed
    unsigned underUntil = 0;
} g_skate;

// Menu option 0 means Off; the remaining options are the engine catalog in ID order.
constexpr const char* kGestureNames[] = {
    "Off", "Air Guitar", "Airplane", "Boxing", "Bruce Lee", "Check the Time", "Devil",
    "Double Guns", "Dunno", "Finger Wag", "Fists", "Bicep Flex", "Flip Table", "Fonzie",
    "Freedom", "Fist", "Get Away", "Get Outta Here", "Handcuffs", "High Pump",
    "Low Pump", "Prewind", "Peace", "Point", "Raise the Roof", "Shaka", "Shrug",
    "Point to the Sky", "Snap", "Soul Arch", "Spock", "Surf's Up", "Swing High",
    "Swing Low", "Throw Arms", "Thumbs Down", "Wings", "Yard Sale",
};
constexpr int kLegacyGestures[] = {0, 25, 5, 23, 24};
constexpr WORD kGestureButtons[] = {XINPUT_GAMEPAD_DPAD_UP, XINPUT_GAMEPAD_DPAD_DOWN,
                                    XINPUT_GAMEPAD_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_RIGHT};

struct BoardColor {
    const char* name;
    float red, green, blue;
};
constexpr BoardColor kBoardColors[] = {
    {"Stock", 1.f, 1.f, 1.f},
    {"Sunset", 1.f, 0.48f, 0.30f},
    {"Reef", 0.30f, 0.92f, 0.88f},
    {"Lilac", 0.77f, 0.53f, 1.f},
    {"Charcoal", 0.42f, 0.43f, 0.47f},
};

struct ClothingPiece { const char* texture; const char* model; };
struct Outfit {
    const char* name;
    ClothingPiece top, pants, shoes;
};
constexpr Outfit kOutfits[] = {
    {"Session outfit", {}, {}, {}},
    {"Street", {"tshirtwhite", "tshirt"}, {"jeansdenim", "jeans"}, {"sneakerbincblk", "sneaker"}},
    {"Park", {"hoodyAgreen", "hoodyA"}, {"tracktrwhstr", "tracktr"}, {"sneakerprowht", "sneaker"}},
    {"Night", {"hoodyAblack", "hoodyA"}, {"tracktrblue", "tracktr"}, {"sneakerheatblk", "sneaker"}},
};

enum KitRow { GestureUp, GestureDown, GestureLeft, GestureRight, SkaterOutfit, DeckColor, WheelColor, KitRows };
constexpr const char* kKitRows[] = {"D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right",
                                    "Skater outfit", "Deck color", "Wheel color"};
constexpr const wchar_t* kKitKeys[] = {L"GestureUp", L"GestureDown", L"GestureLeft", L"GestureRight", nullptr, L"Deck", L"Wheels"};
constexpr const wchar_t* kLegacyGestureKeys[] = {L"Up", L"Down", L"Left", L"Right"};
constexpr int kKitChoices[] = {std::size(kGestureNames), std::size(kGestureNames), std::size(kGestureNames),
    std::size(kGestureNames), std::size(kOutfits), std::size(kBoardColors), std::size(kBoardColors)};

struct SkateKit {
    int choice[KitRows] = {kLegacyGestures[1], kLegacyGestures[2], kLegacyGestures[3], kLegacyGestures[4], 0, 0, 0};
    int row = GestureUp;
    bool open = false;
    WORD buttons = 0;
    bool gesturePressed = false;
    int previewRow = -1;
    ULONGLONG previewAt = 0;
    int publishedGesture = -1;
    bool previewStarted = false;
    CPedClothesDesc* clothes = nullptr;
    unsigned int originalModels[3] = {};
    unsigned int originalTextures[3] = {};
    bool clothesSaved = false;
    std::string note;
    ULONGLONG noteUntil = 0;
} g_kit;

bool SkatingNow() {
    return g_skate.active;
}

// Aiming and shooting on the board (user 2026-10-10, "Option 1"): hold RB
// with a gun out to aim (GTA's on-foot Target button in GInput set 1), LB
// fires (B stays Skate's brake), RT does Skate's RB plant meanwhile. A
// close target in view is locked on (GTA's own marker); with none, the
// right stick moves GTA's crosshair (free aim). The camera zooms in a
// little. D-pad left/right (without LB) switches guns. See UpdateAim.
// A one-handed gun aimed near his way of travel keeps its hand; past a limit
// picked at random between these each time the aim comes near it, it's
// handed over (user 2026-10-13: first 30 deg, then "a little dynamic and
// random, but still when it would make sense ... 10 minimum and 50 max").
constexpr float kKeepHandLeast = 10.f * 3.14159265f / 180.f, kKeepHandMost = 50.f * 3.14159265f / 180.f;

struct Aim {
    bool active = false;       // aiming this frame
    float zoom = 0.f;          // 0..1, eased in and out (the camera)
    float arm = 0.f;           // 0..1, the arm raised (its own, softer timing)
    int weapon = 0;            // the gun in his hand (0: none), for AimBody
    float carry = 0.f;         // 0..1, a two-handed gun held in both hands (eased)
    int gunHand = 0;           // the pistol's hand: 0 right, 1 left (SwapsHands)
    float swap = 0.f;          // 0..1 while it changes hands (0: not changing)
    int swapTo = 0;
    ULONGLONG swappedUntil = 0; // no hand-over back before then
    bool keptLogged = false;    // "stays in the ... hand" logged for this stretch (aimed near his way of travel)
    float keepHand = -1.f;      // this stretch's limit (rad, kKeepHandLeast..Most; < 0: pick one)
    ULONGLONG beyondSince = 0;  // the locked target has been past the gun's reach since then
    CVector chestPos, chestRight; // the riding chest, from the last posed frame
    bool haveChest = false;
    CVector armPoint;          // where the arm points: glides after `point` (no snapping)
    int targetRef = -1;        // locked ped (pool reference), -1 none
    int droppedRef = -1;       // a target the stick just pulled away from...
    ULONGLONG droppedUntil = 0; // ...not locked again until then
    float sx = 0.53f, sy = 0.4f; // free aim: the crosshair on screen (fractions; starts where GTA's third-person one sits)
    CVector dir{0.f, 1.f, 0.f};   // where the gun points (world, unit)
    CVector point;             // where the shots go (world)
    bool havePoint = false;
    CVector hand;              // the gun hand, from the last posed frame
    bool haveHand = false;
    WORD buttons = 0;          // last frame's pad
    ULONGLONG nextShot = 0;
    int shots = 0;
    // test mode: the pad is `aimhold`'s buttons and stick
    bool test = false;
    WORD testButtons = 0;
    SHORT testRight[2] = {};
    SHORT testLeft[2] = {};
    bool traceArms = false;    // test mode, SK_ARM_TRACE 1: AimBody logs how far each arm reaches
    CVector muzzle;            // the gun's barrel tip as last drawn (AimBody)
    bool haveMuzzle = false;
    ULONGLONG lastShotAt = 0;  // the pump shotgun pumps after each shot (AimBody)
    float foreMiss = 0.f;      // tests: how far the front hand ended from the gun (AimBody)
    float chestTurn = 0.f;     // the chest's turn toward the aim, rad (AimBody: rate-limited)
    float dbgPull = 0.f, dbgReach = 0.f; // tests: the long gun pulled in for the front hand, its grip's distance from the shoulder
    float grip = 0.f;          // 0..1, the gun hand's fingers closed round a gun on the board (eased)
    float buttMiss = 0.f;      // tests: how far a braced stock's butt ended from the shoulder pocket (AimBody)
    float dbgRoll = 0.f;       // tests: how far (rad) the front hand's shoulder rolled forward to reach (AimBody)
    // Akimbo (user 2026-10-11): GTA gives CJ two of the gun at a high enough
    // weapon skill (its weapon info's twin flag at his skill). Then both arms
    // aim, no hand-overs, and each gun fires from its own hand when that arm
    // can point at the target ([0] right, [1] left).
    bool twin = false;
    bool handCanFire[2] = {true, true};
    bool twinLeftNext = false; // akimbo: the guns take turns (Shoot)
    bool twinBoth = false;     // ...both able to point at the target (twice the pace)
    CVector muzzle2;           // the left hand's barrel tip (twin)
    bool haveMuzzle2 = false;
    unsigned blockedSince = 0; // fire held but no shot since then (game ms; Shoot logs why after 3 s)
    bool blockedLogged = false;
    float reload = 0.f;        // 0..1 through GTA's reload of a ReloadAnimated gun (0: not reloading)
    unsigned reloadFrom = 0, reloadTotal = 0; // its start and length, game ms
    CVector cutAt;             // where DrawHeldGun's clip plane crosses the barrel (AimBody, this frame)
    bool noCut = false;        // GTA's reload animation holds the gun this frame: no stock cut
    unsigned cutFrame = 0;
    // The last shot's kick, GTA's fire animation (RecoilAnimated guns): its
    // anim group, the shot's game ms, and GTA's loop times in it (s).
    int recoilGroup = -1;
    unsigned recoilFrom = 0;
    float recoilStart = 0.f, recoilFire = 0.f, recoilEnd = 0.f;
    // Free aim pushed past the screen's left/right edge turns Skate's camera
    // round the skater (rad, + to the left; user 2026-10-11), at the speed the
    // crosshair moves; let go of RB and it pans back.
    float camTurn = 0.f;
    // A throw (Throwable weapons, UpdateThrow): 0 none, 1 winding up (GTA's
    // start-throw), 2 throwing (GTA's throw); LB let go since it began; this
    // throw's thing is out; GTA's throw arms on him, 0..1 (eased, ApplyRig).
    int throwPhase = 0;
    bool throwLetGo = false, thrown = false;
    float throwW = 0.f;
    bool minigunPose = false;  // GTA's minigun hold is playing on him (SetMinigunOverlay)
} g_aim;

constexpr float kChestTurnRate = 5.f; // rad/s the chest may turn while aiming
constexpr float kGunHandSpeed = 4.f;  // m/s a one-handed gun's hand may move from his shoulder

constexpr float kPumpStroke = 0.08f; // m the pump shotgun's front hand slides back after a shot (its pump is 10 cm long)

bool g_toggleHeld = false;
bool g_readyAnnounced = false;

// Clicking both sticks (L3 + R3) gets on and off; see stick_combo.h. The
// sticks are read from XInput directly, so this works with or without GInput.
struct PadSticks {
    StickCombo combo;
    ULONGLONG retryAt[XUSER_MAX_COUNT] = {};

    void Read(bool& left, bool& right) {
        left = right = false;
        ULONGLONG now = GetTickCount64();
        for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
            if (now < retryAt[i]) continue;
            XINPUT_STATE s{};
            if (XInputGetState(i, &s) != ERROR_SUCCESS) {
                retryAt[i] = now + 2000; // probing an empty slot is slow; don't do it every frame
                continue;
            }
            left |= (s.Gamepad.wButtons & XINPUT_GAMEPAD_LEFT_THUMB) != 0;
            right |= (s.Gamepad.wButtons & XINPUT_GAMEPAD_RIGHT_THUMB) != 0;
        }
    }

    // True on the frame the combo completes; also rewrites the game's view
    // of the two stick buttons (on foot only).
    bool Update(CPlayerPed* ped, bool skating, ULONGLONG window) {
        bool left, right;
        Read(left, right);
        bool onFoot = ped && !ped->bInVehicle && !FindPlayerVehicle(-1, false);
        ULONGLONG now = GetTickCount64();
        bool fired = combo.Update(left, right, onFoot, skating, now, window);
        if (onFoot) {
            CControllerState& s = CPad::GetPad(0)->NewState;
            combo.Apply(s.ShockButtonL, s.ShockButtonR, now);
        }
        return fired;
    }
} g_sticks;

// The mod's messages, in its own help box where GTA's sits (DrawToast), so
// they can show button icons: "{L3}" and the rest (buttons.h).
struct Toast {
    std::string text;
    ULONGLONG shownAt = 0, until = 0;
} g_toast;

void Message(const std::string& text) {
    g_toast.text = text;
    g_toast.shownAt = GetTickCount64();
    g_toast.until = g_toast.shownAt + 4500 + 40 * text.size();
}

// The toggle key as a key cap, e.g. "{KEY:J}".
std::string ToggleKeyIcon() {
    int k = g_cfg.toggleKey;
    std::string name = (k >= 'A' && k <= 'Z') || (k >= '0' && k <= '9') ? std::string(1, static_cast<char>(k))
                       : k >= VK_F1 && k <= VK_F12 ? "F" + std::to_string(k - VK_F1 + 1)
                                                    : "KEY";
    return "{KEY:" + name + "}";
}

bool ToggleKeyPressed() {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    bool held = pid == GetCurrentProcessId() && (GetAsyncKeyState(g_cfg.toggleKey) & 0x8000);
    bool pressed = held && !g_toggleHeld;
    g_toggleHeld = held;
    return pressed;
}

// Why CJ can't skate right now (`why` is null if he can), and whether
// stopping for that reason keeps the board's momentum: a death or knockdown
// does; a script warp or cutscene must not fling him.
struct Blocked {
    const char* why = nullptr;
    bool momentum = false;
};

// Not CPed::IsPedInControl: that refuses mid-air (jumping onto the board is
// allowed) and ignores knockdowns anyway. Hits while skating become Skate
// bails once vehicles are in Skate's world (step 3).
Blocked Blocker(CPlayerPed* ped) {
    if (!ped) return {"no player"};
    if (!ped->IsAlive()) return {"the player died", true};
    if (ped->m_ePedState == PEDSTATE_ARRESTED) return {"the player was busted"};
    if (ped->bInVehicle || FindPlayerVehicle(-1, false)) return {"the player is in a vehicle"};
    if (CCutsceneMgr::ms_running) return {"a cutscene is running"};
    if (FrontEndMenuManager.m_bMenuActive) return {"the menu is open"};
    if (CPad::GetPad(0)->DisablePlayerControls) return {"a script has taken control of the player"};
    return {};
}

bool Check(int result, const char* what) {
    if (result >= 0) return true;
    Log("%s failed: %s", what, g_api.last_error());
    return false;
}

// Step 2 collision: a flat square at the given height. Real San Andreas
// collision replaces this in step 3.
bool InstallFloor(const CVector& centre) {
    float h = g_cfg.floorSize * 0.5f, z = centre.z;
    float tris[18] = {
        centre.x - h, centre.y - h, z, centre.x + h, centre.y - h, z, centre.x + h, centre.y + h, z,
        centre.x - h, centre.y - h, z, centre.x + h, centre.y + h, z, centre.x - h, centre.y + h, z,
    };
    if (!Check(g_api.install_collision(g_session, tris, 2, nullptr, nullptr, 0), "sk_install_collision")) return false;
    g_skate.floorCentre = centre;
    return true;
}

// ------------------------------------------------------------------ world

// San Andreas collision near the skater, handed to Skate as world-space
// triangles: buildings (terrain included), objects (benches, fences, rails)
// and stopped or slow vehicles, found through the world's 50 m sectors. Skate
// finds the grind rails in it and builds it on a background thread.
struct World {
    std::vector<float> tris; // reused between gathers
    CVector centre;          // of the world installed or building
    int pending = 0;         // generation still building, 0 = none
    ULONGLONG refreshAt = 0;
    std::vector<std::pair<CVehicle*, CVector>> cars; // in that world, and where they were
    std::vector<CVehicle*> pendingCars; // the cars in the world still building
    std::vector<CVehicle*> liveCars;    // the cars Skate actually has (the world it runs on)
    ULONGLONG carsCheckAt = 0;
    ULONGLONG carsRebuildAt = 0; // cars may trigger a rebuild again from then
    uint64_t hash = 0;           // of the triangles last handed to Skate
    int liveGeneration = 0;      // the world Skate runs on (tests: SK_JITTER_TRACE)
} g_world;
bool g_jitterTrace = false;      // tests: SK_JITTER_TRACE 1 logs every frame's skater and camera

bool LiveCar(CVehicle* car) {
    return std::find(g_world.liveCars.begin(), g_world.liveCars.end(), car) != g_world.liveCars.end();
}

// Skitching (UpdateSkitch): holding onto a car or bike's back (left stick
// up to grab, A or B to let go).
struct Skitch {
    CVehicle* car = nullptr;   // held, or the last one let go of
    bool holding = false;
    bool stickBlocked = false; // the left stick must come back down before grabbing again
    bool leftArm = false;      // the arm on the car
    float lateral = 0.f;       // where along the bumper (m from its middle, + to the car's right)
    float grab = 0.f;          // the arm's reach to the bumper, eased 0..1
    CVector hand;              // where the hand holds the car (world)
    CVector carFwd;            // the car's way (horizontal): the camera looks along it
    ULONGLONG releasedAt = 0;
    ULONGLONG airSince = 0;
    WORD buttons = 0;          // last frame's pad (A/B presses let go)
    // Where the hand's point on the car is round him (SkitchBody, last posed
    // frame), seen from above, radians: 0 out past his leading shoulder, +
    // round in front of his chest (his toes' side), - behind his back (his
    // heels'). Past what a real hold can do he lets go (badSince).
    float around = 0.f;
    bool haveAround = false;
    ULONGLONG badSince = 0;
} g_skitch;

// He is still right behind the car let go of (up to a metre back, to 0.4 m
// into its box: the board's nose sat under its bumper): a stopped car made
// solid again there bailed him (user 2026-10-11: let go quickly at a red
// light). Farther in, it's solid again: he must not roll through it.
bool StillOver(CVehicle* car) {
    if (!car || !CPools::ms_pVehiclePool || !CPools::ms_pVehiclePool->IsObjectValid(car) || !car->m_matrix) return false;
    CColModel* col = car->GetColModel();
    if (!col) return false;
    const CMatrix& m = *car->m_matrix;
    const CBox& box = col->m_boundBox;
    const float* r = g_skate.pose.root;
    CVector d = CVector(r[12], r[13], r[14]) - m.GetPosition();
    const CVector &ri = m.GetRight(), &fw = m.GetForward();
    float x = d.x * ri.x + d.y * ri.y + d.z * ri.z, y = d.x * fw.x + d.y * fw.y + d.z * fw.z;
    return x > box.m_vecMin.x - 0.7f && x < box.m_vecMax.x + 0.7f && y > box.m_vecMin.y - 1.f && y < box.m_vecMin.y + 0.4f;
}

// The car held, and for `ms` after letting go: it isn't a car to crash into,
// nor a car in Skate's world (stopped at a light, its copy would stay behind
// when it pulls away). `whileOver`: nor while he's still where it is (for the
// world; it can still knock him if he rides into it after letting go).
bool SkitchCar(CVehicle* car, ULONGLONG ms, bool whileOver = false) {
    if (!car || car != g_skitch.car) return false;
    return g_skitch.holding || GetTickCount64() < g_skitch.releasedAt + ms || (whileOver && StillOver(car));
}

// Car changes rebuild his world only where he could get to soon (2026-10-11 performance, user
// chose it: in traffic, any car stopping or pulling away within 25 m rebuilt
// his world up to 4 times a second, 5-7 ms of building each, which competes
// with GTA on a slow PC's few cores): within kCarReach of him any way (he
// can turn, stop, ollie), or along his way for the next kCarLookAhead seconds
// (kCarPathWidth either side). Other changes wait for the regular refresh
// (CollisionRefreshSeconds) or until he heads their way; a car that drove
// off can still knock him (CheckCarHits), its copy left far off can't be
// reached before then.
constexpr float kCarReach = 8.f;     // m
constexpr float kCarLookAhead = 2.f; // s
constexpr float kCarPathWidth = 4.f; // m, a car's half length and some

bool CarSpotInReach(const CVector& skater, const float* velocity, const CVector& at) {
    CVector d(at.x - skater.x, at.y - skater.y, 0.f);
    if (d.Magnitude() < kCarReach) return true;
    CVector v(velocity[0], velocity[1], 0.f);
    float speed = v.Magnitude();
    if (!std::isfinite(speed)) return true;
    if (speed < 0.5f) return false;
    CVector way = v * (1.f / speed);
    float along = d.x * way.x + d.y * way.y;
    if (along < 0.f || along > speed * kCarLookAhead + kCarPathWidth) return false;
    return (d - way * along).Magnitude() < kCarPathWidth;
}

// FNV-1a over a gather, to skip handing Skate the same world again.
uint64_t HashTris(const std::vector<float>& tris) {
    uint64_t h = 14695981039346656037ull;
    const auto* p = reinterpret_cast<const unsigned char*>(tris.data());
    for (size_t i = 0, n = tris.size() * sizeof(float); i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// Cars slower than this (5 mph) are part of Skate's world, so riding into one
// is Skate's own collision; faster ones knock him off (see CheckCarHits). A
// car already in it stays until it passes kCarLeaveSpeed (2026-10-11: a car
// creeping at a light dropped in and out of the world every second).
constexpr float kCarMovingSpeed = 2.2f; // m/s
constexpr float kCarLeaveSpeed = 3.0f;  // m/s
// A car change he could get to soon rebuilds his world within a quarter
// second (the user ollied onto a car that had just stopped: it came into
// Skate's world ~1 s later, with him inside it), and not more often.
constexpr ULONGLONG kCarUrgentMs = 250;
std::vector<std::pair<CVehicle*, CVector>> g_gatheredCars; // per gather

constexpr float kWorldBelow = 30.f, kWorldAbove = 40.f; // vertical reach of a gather

struct PackedVertex {
    int16_t x, y, z; // SA collision vertices, in 1/128 m
};

struct Xform {
    CVector right, fwd, up, pos;
    CVector Apply(const CVector& v) const { return pos + right * v.x + fwd * v.y + up * v.z; }
};

// Buildings without a matrix are placed by position and heading only.
Xform XformOf(CEntity* e) {
    if (e->m_matrix) {
        const CMatrix& m = *e->m_matrix;
        return {m.GetRight(), m.GetForward(), m.GetUp(), m.GetPosition()};
    }
    float c = std::cos(e->m_placement.m_fHeading), s = std::sin(e->m_placement.m_fHeading);
    return {CVector(c, s, 0.f), CVector(-s, c, 0.f), CVector(0.f, 0.f, 1.f), e->m_placement.m_vPosn};
}

struct Bounds {
    CVector lo, hi;
    bool Touches(const CVector& a, const CVector& b, const CVector& c) const {
        return std::fmax(a.x, std::fmax(b.x, c.x)) >= lo.x && std::fmin(a.x, std::fmin(b.x, c.x)) <= hi.x &&
               std::fmax(a.y, std::fmax(b.y, c.y)) >= lo.y && std::fmin(a.y, std::fmin(b.y, c.y)) <= hi.y &&
               std::fmax(a.z, std::fmax(b.z, c.z)) >= lo.z && std::fmin(a.z, std::fmin(b.z, c.z)) <= hi.z;
    }
};

void AddTri(std::vector<float>& out, const Bounds& bounds, const CVector& a, const CVector& b, const CVector& c) {
    if (!bounds.Touches(a, b, c)) return;
    out.insert(out.end(), {a.x, a.y, a.z, b.x, b.y, b.z, c.x, c.y, c.z});
}

// A box as 12 outward-facing triangles.
void AddBox(std::vector<float>& out, const Bounds& bounds, const Xform& x, const CVector& mn, const CVector& mx) {
    CVector p[8];
    for (int i = 0; i < 8; i++) {
        p[i] = x.Apply(CVector(i & 1 ? mx.x : mn.x, i & 2 ? mx.y : mn.y, i & 4 ? mx.z : mn.z));
    }
    static const int faces[6][4] = {{0, 2, 3, 1}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 4, 6, 2}, {1, 3, 7, 5}};
    for (const auto& f : faces) {
        AddTri(out, bounds, p[f[0]], p[f[1]], p[f[2]]);
        AddTri(out, bounds, p[f[0]], p[f[2]], p[f[3]]);
    }
}

int g_unloaded = 0; // entities in range whose collision isn't streamed in, per gather

// `dummy`: an object the game hasn't made real yet (it does near CJ); it has
// the object's collision but isn't collidable itself. True if it was added.
bool AddEntity(CEntity* e, const Bounds& bounds, std::vector<float>& out, int& entities, bool dummy = false) {
    if (!e || e->m_nScanCode == CWorld::ms_nCurrentScanCode) return false;
    if (g_dropper.IsOurModel(e->m_nModelIndex)) return false; // Skate has their own collision (sk_objects_set)
    if (dummy ? !e->bIsVisible || e->m_nAreaCode != CGame::currArea : !e->bUsesCollision) return false;
    e->m_nScanCode = CWorld::ms_nCurrentScanCode; // big entities sit in many sectors
    CBaseModelInfo* info = CModelInfo::GetModelInfo(e->m_nModelIndex);
    CColModel* col = info ? info->m_pColModel : nullptr;
    if (!col) return false;
    CCollisionData* data = col->m_pColData; // null until streamed in
    if (!data) {
        g_unloaded++;
        return false;
    }
    Xform x = XformOf(e);
    CVector c = x.Apply(col->m_boundSphere.m_vecCenter);
    float r = col->m_boundSphere.m_fRadius;
    if (c.x + r < bounds.lo.x || c.x - r > bounds.hi.x || c.y + r < bounds.lo.y || c.y - r > bounds.hi.y ||
        c.z + r < bounds.lo.z || c.z - r > bounds.hi.z) {
        return false;
    }
    const auto* v = reinterpret_cast<const PackedVertex*>(data->m_pVertices);
    auto vertex = [&](unsigned i) { return x.Apply(CVector(v[i].x / 128.f, v[i].y / 128.f, v[i].z / 128.f)); };
    for (int i = 0; i < data->m_nNumTriangles && v; i++) {
        // SA's face normal is (C - A) x (B - A) (CColTrianglePlane), the
        // opposite winding to Skate's, so B and C swap.
        const CColTriangle& t = data->m_pTriangles[i];
        AddTri(out, bounds, vertex(t.m_nVertA), vertex(t.m_nVertC), vertex(t.m_nVertB));
    }
    for (int i = 0; i < data->m_nNumBoxes; i++) {
        AddBox(out, bounds, x, data->m_pBoxes[i].m_vecMin, data->m_pBoxes[i].m_vecMax);
    }
    for (int i = 0; i < data->m_nNumSpheres; i++) { // as boxes: close enough to skate into
        const CColSphere& s = data->m_pSpheres[i];
        CVector extent(s.m_fRadius, s.m_fRadius, s.m_fRadius);
        AddBox(out, bounds, x, s.m_vecCenter - extent, s.m_vecCenter + extent);
    }
    entities++;
    return true;
}

// Collects the collision within `radius` of `centre` into `out`, from
// kWorldBelow under the lower of the centre and the skater's height `skaterZ`
// to kWorldAbove over the higher, so the ground he is on is always in it.
int GatherWorld(const CVector& centre, float skaterZ, float radius, std::vector<float>& out) {
    out.clear();
    Bounds bounds{CVector(centre.x - radius, centre.y - radius, std::fmin(centre.z, skaterZ) - kWorldBelow),
                  CVector(centre.x + radius, centre.y + radius, std::fmax(centre.z, skaterZ) + kWorldAbove)};
    int entities = 0;
    g_unloaded = 0;
    g_gatheredCars.clear();
    CWorld::AdvanceCurrentScanCode();
    int x0 = std::max(0, static_cast<int>(CWorld::GetSectorX(bounds.lo.x)));
    int x1 = std::min(NUMSECTORS_X - 1, static_cast<int>(CWorld::GetSectorX(bounds.hi.x)));
    int y0 = std::max(0, static_cast<int>(CWorld::GetSectorY(bounds.lo.y)));
    int y1 = std::min(NUMSECTORS_Y - 1, static_cast<int>(CWorld::GetSectorY(bounds.hi.y)));
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            CSector* sector = CWorld::GetSector(x, y);
            for (auto* n = reinterpret_cast<CPtrNodeSingleLink*>(sector->m_buildingList.GetNode()); n; n = n->pNext) {
                AddEntity(static_cast<CEntity*>(n->pItem), bounds, out, entities);
            }
            // Street furniture farther from CJ (or all of it, just after a
            // respawn) is still a dummy; a real object removes its dummy.
            for (auto* n = reinterpret_cast<CPtrNodeDoubleLink*>(sector->m_dummyList.GetNode()); n; n = n->pNext) {
                AddEntity(static_cast<CEntity*>(n->pItem), bounds, out, entities, true);
            }
            CRepeatSector* repeat = CWorld::GetRepeatSector(x % NUMREPEATSECTORS_X, y % NUMREPEATSECTORS_Y);
            for (auto* n = reinterpret_cast<CPtrNodeDoubleLink*>(repeat->m_lists[2].GetNode()); n; n = n->pNext) {
                AddEntity(static_cast<CEntity*>(n->pItem), bounds, out, entities); // objects
            }
            if (!g_cfg.parkedCarsCollide) continue;
            for (auto* n = reinterpret_cast<CPtrNodeDoubleLink*>(repeat->m_lists[0].GetNode()); n; n = n->pNext) {
                auto* car = static_cast<CVehicle*>(n->pItem); // stopped or slow: see kCarMovingSpeed
                if (!car || SkitchCar(car, 1000, true)) continue;
                bool known = std::any_of(g_world.cars.begin(), g_world.cars.end(), [car](const auto& c) { return c.first == car; });
                if (car->m_vecMoveSpeed.Magnitude() * 50.f < (known ? kCarLeaveSpeed : kCarMovingSpeed) && AddEntity(car, bounds, out, entities)) {
                    g_gatheredCars.emplace_back(car, car->GetPosition());
                }
            }
        }
    }
    return entities;
}

// Gathers around `centre` and has Skate build it in the background.
void QueueWorld(const CVector& centre, float skaterZ, const char* why) {
    ULONGLONG started = GetTickCount64();
    int entities = GatherWorld(centre, skaterZ, g_cfg.worldRadius, g_world.tris);
    g_world.refreshAt = started + static_cast<ULONGLONG>(g_cfg.worldRefresh * 1000.f);
    if (g_world.tris.size() < 9) return; // nothing streamed in here yet: keep the current world
    uint64_t hash = HashTris(g_world.tris);
    if (hash == g_world.hash) { // the same world again: nothing to build
        g_world.centre = centre;
        g_world.cars = g_gatheredCars;
        if (!g_world.pending) { // the same cars as the world Skate has
            g_world.liveCars.clear();
            for (const auto& c : g_gatheredCars) g_world.liveCars.push_back(c.first);
        }
        return;
    }
    int generation = g_api.queue_world(g_session, g_world.tris.data(), static_cast<uint32_t>(g_world.tris.size() / 9));
    if (!Check(generation, "sk_queue_world")) return;
    g_world.pending = generation;
    g_world.centre = centre;
    g_world.cars = g_gatheredCars;
    g_world.pendingCars.clear();
    for (const auto& c : g_gatheredCars) g_world.pendingCars.push_back(c.first);
    g_world.hash = hash;
    g_perf.worlds++;
    Log("World %d queued around %.0f %.0f %.0f (%s): %d entities (%d not streamed in), %zu triangles, gathered in %llu ms",
        generation, centre.x, centre.y, centre.z, why, entities, g_unloaded, g_world.tris.size() / 9, GetTickCount64() - started);
}

// The world under a skater who starts (or is put back by Skate's respawn)
// there, built right away (about 70 ms), or a flat floor if no collision is
// loaded there. Collision the game hasn't streamed in yet is loaded first.
bool InstallWorldAt(const CVector& centre, float skaterZ) {
    ULONGLONG started = GetTickCount64();
    int entities = GatherWorld(centre, skaterZ, g_cfg.worldRadius, g_world.tris);
    if (g_unloaded > 0) {
        CVector at = centre;
        CStreaming::LoadSceneCollision(&at);
        entities = GatherWorld(centre, skaterZ, g_cfg.worldRadius, g_world.tris);
    }
    g_world.pending = 0;
    g_world.centre = centre;
    g_world.refreshAt = started + static_cast<ULONGLONG>(g_cfg.worldRefresh * 1000.f);
    if (g_world.tris.size() >= 9 * 8) {
        int generation = g_api.install_world(g_session, g_world.tris.data(), static_cast<uint32_t>(g_world.tris.size() / 9));
        SkWorldInfo info{};
        if (Check(generation, "sk_install_world") && Check(g_api.world_info(g_session, &info), "sk_world_info")) {
            Log("World %d installed around %.0f %.0f %.0f: %d entities (%d not streamed in), %u triangles, %u rails, %llu ms",
                generation, centre.x, centre.y, centre.z, entities, g_unloaded, info.triangles, info.rails,
                GetTickCount64() - started);
            g_world.cars = g_gatheredCars;
            g_world.liveCars.clear();
            for (const auto& c : g_gatheredCars) g_world.liveCars.push_back(c.first);
            g_world.hash = HashTris(g_world.tris);
            g_world.liveGeneration = generation;
            return true;
        }
    }
    Log("No San Andreas collision loaded here (%d entities); using a flat floor", entities);
    g_world.cars.clear();
    g_world.liveCars.clear();
    g_world.hash = 0;
    return InstallFloor(centre);
}

// Whether the cars in the skater's world are still as gathered: none moved
// off or sped up, and no car slowed into it (stopped at a light, say), where
// he could get to soon (CarSpotInReach: the spot a car left, where its copy
// in his world still stands, and the spot a slow car is at now). Otherwise
// the world is rebuilt, so stopped cars are solid where they are and a car
// that drove off leaves nothing behind.
bool CarsChanged(const CVector& skater, const float* velocity) {
    if (!g_cfg.parkedCarsCollide || !CPools::ms_pVehiclePool) return false;
    const float range = g_cfg.worldRadius * 0.7f; // what his world holds round him ("near" is a Windows macro)
    auto matters = [&](const CVector& at) { return (at - skater).Magnitude() < range && CarSpotInReach(skater, velocity, at); };
    std::vector<bool> seen(g_world.cars.size(), false);
    bool changed = false;
    for (int i = 0; i < CPools::ms_pVehiclePool->m_nSize; i++) {
        CVehicle* car = CPools::ms_pVehiclePool->GetAt(i);
        if (!car || SkitchCar(car, 1000, true)) continue; // left out of his world while held
        CVector at = car->GetPosition();
        float speed = car->m_vecMoveSpeed.Magnitude() * 50.f;
        auto known = std::find_if(g_world.cars.begin(), g_world.cars.end(), [car](const auto& c) { return c.first == car; });
        if (known != g_world.cars.end()) {
            seen[known - g_world.cars.begin()] = true;
            if (speed >= kCarLeaveSpeed || (at - known->second).Magnitude() > 0.4f) {
                changed = changed || matters(known->second) || (speed < kCarMovingSpeed && matters(at)); // its old copy; it slowed again there
            }
        } else if (speed < kCarMovingSpeed && car->bUsesCollision) {
            changed = changed || matters(at);
        }
    }
    for (size_t k = 0; !changed && k < seen.size(); k++) { // a car that's gone (deleted)
        if (!seen[k]) changed = matters(g_world.cars[k].second);
    }
    return changed;
}

// Keeps the skater's world around him, a little ahead of where he's going.
void StreamWorld() {
    if (g_world.pending) {
        SkWorldInfo info{};
        if (!Check(g_api.world_info(g_session, &info), "sk_world_info") || static_cast<int>(info.generation) < g_world.pending) {
            return;
        }
        Log("World %u ready: %u triangles, %u rails, %zu cars, built in %.0f ms (%u failed builds so far)", info.generation,
            info.triangles, info.rails, g_world.pendingCars.size(), info.build_ms, info.failures);
        g_world.pending = 0;
        g_world.liveCars = g_world.pendingCars;
        g_world.liveGeneration = static_cast<int>(info.generation);
    }
    const float* r = g_skate.pose.root;
    const float* v = g_skate.pose.velocity;
    CVector skater(r[12], r[13], r[14]);
    // Centre on the ground, never on the skater's own height (a skater who
    // fell must not drag his world down after him), searched from just above
    // him: from higher up, a bridge or freeway overhead was taken for the
    // ground and the street under it left out of the world.
    auto groundBelow = [](float x, float y, float z) {
        bool found = false;
        float ground = CWorld::FindGroundZFor3DCoord(x, y, z + 2.f, &found, nullptr);
        return found ? ground : g_world.centre.z; // none: he is under the map; keep the last height
    };
    // Put somewhere outside his world (Skate's respawn at a session marker):
    // have the game load that area's collision and buildings now (it streams
    // them in around CJ only over the next few seconds), then build his world
    // there right away rather than in the background.
    float sx = skater.x - g_world.centre.x, sy = skater.y - g_world.centre.y;
    if (std::sqrt(sx * sx + sy * sy) > g_cfg.worldRadius * 0.6f) {
        Log("The skater left his world (respawned?) at %.0f %.0f %.0f", skater.x, skater.y, skater.z);
        CStreaming::LoadSceneCollision(&skater);
        InstallWorldAt(CVector(skater.x, skater.y, groundBelow(skater.x, skater.y, skater.z)), skater.z);
        return;
    }
    float lead = std::fmin(0.8f, 20.f / std::fmax(1.f, std::sqrt(v[0] * v[0] + v[1] * v[1]))); // at most 20 m ahead
    CVector ahead(skater.x + v[0] * lead, skater.y + v[1] * lead, 0.f);
    ahead.z = groundBelow(ahead.x, ahead.y, skater.z);
    float dx = ahead.x - g_world.centre.x, dy = ahead.y - g_world.centre.y;
    ULONGLONG now = GetTickCount64();
    // Cars are checked every frame (a walk over the vehicle pool); a change
    // he could get to soon rebuilds after a quarter second at most, others
    // wait for the regular refresh.
    bool carsChanged = false;
    if (now >= g_world.carsCheckAt && now >= g_world.carsRebuildAt) carsChanged = CarsChanged(skater, v);
    bool movedOn = std::sqrt(dx * dx + dy * dy) >= g_cfg.worldRebuild;
    if (!movedOn && now < g_world.refreshAt && !carsChanged) return;
    g_world.carsRebuildAt = now + kCarUrgentMs;
    QueueWorld(ahead, skater.z, carsChanged ? "a car changed where he can reach" : movedOn ? "he moved on" : "regular refresh");
}

// Puts CJ where the skater is. The root's translation is at the skater's
// feet; its -Y axis is the way the skater faces (skate_ffi maps Skate's +Z
// forward that way).
void PlaceCJ(CPlayerPed* ped) {
    const float* r = g_skate.pose.root;
    CVector pos(r[12], r[13], r[14] + g_cfg.feetOffset);
    float heading = std::atan2(-r[5], -r[4]) - kPi * 0.5f;
    ped->SetHeading(heading);
    ped->SetPosn(pos);
    ped->m_fHeadingCurrent = heading;
    ped->m_fHeadingGoal = heading;
    ped->m_vecMoveSpeed = CVector(0.f, 0.f, 0.f);
    ped->m_vecTurnSpeed = CVector(0.f, 0.f, 0.f);
    ped->bIsStanding = true;
    ped->bWasStanding = true;
    ped->UpdateRwMatrix();
    ped->UpdateRwFrame();
    ped->RemoveAndAdd();
    g_skate.placed = pos;
}

// ------------------------------------------------------------------ camera

// Skate 3's camera (computed by the engine) replaces the game's while
// skating. It is written into the active CCam right after CCam::Process,
// inside CCamera::Process, so everything the game derives from the camera
// later in the frame (matrices, culling, LODs, coronas, blur, FOV through
// Widescreen Fix) is built from it. Getting on blends from the game's camera;
// getting off turns the game's camera to look the same way (tilted down if
// CJ leaves mid-air) and blends back to it.
struct CamPose {
    CVector pos, fwd, up;
    float fov; // in the game's FOV convention
};

// The automated test's camera (see AutoTest below): while on, it replaces
// whatever the game or Skate would show.
struct TestCamera {
    bool on = false;
    CamPose pose{};
} g_testCamera;



struct SkateCamera {
    enum class Phase { Off, In, On, Out };
    Phase phase = Phase::Off;
    ULONGLONG blendStart = 0;
    CamPose last{};       // last Skate pose shown; frozen while blending out
    bool haveLast = false;
} g_cam;

// The object dropper's build camera (UpdateBuildCam): orbits the preview at
// `dist`, `yaw` (SA heading) and `pitch` above it; blended over whatever
// camera is showing by `weight` (0..1, faded by UpdateDropMenu).
struct BuildCam {
    float weight = 0.f;
    bool have = false;
    CamPose pose{};
    CVector target;
    float yaw = 0.f, pitch = 0.4f, dist = 6.f;
} g_bcam;

CVector Cross(const CVector& a, const CVector& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

float Dot(const CVector& a, const CVector& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

CVector Normalised(const CVector& v, const CVector& fallback) {
    float length = v.Magnitude();
    return length > 1e-4f ? v * (1.f / length) : fallback;
}

// Skate's FOV is vertical. The game's FOV is horizontal: for a 4:3 screen
// with Widescreen Fix (which widens it to the real screen itself), or for
// the game's own aspect ratio without it.
float GameFov(float skateVerticalDegrees) {
    static const bool widescreenFix = GetModuleHandleA("GTASA.WidescreenFix.asi") != nullptr;
    float aspect = widescreenFix ? 4.f / 3.f : CDraw::ms_fAspectRatio;
    float half = skateVerticalDegrees * kPi / 360.f;
    return std::atan(std::tan(half) * aspect) * 360.f / kPi;
}

bool SkatePose(CamPose& out) {
    const SkPose& p = g_skate.pose;
    if (!p.has_camera || !(p.camera_fov > 1.f && p.camera_fov < 170.f)) return false;
    out.pos = CVector(p.camera_position[0], p.camera_position[1], p.camera_position[2]);
    out.fwd = Normalised(CVector(p.camera_forward[0], p.camera_forward[1], p.camera_forward[2]), CVector(0.f, 1.f, 0.f));
    out.up = Normalised(CVector(p.camera_up[0], p.camera_up[1], p.camera_up[2]), CVector(0.f, 0.f, 1.f));
    out.fov = GameFov(p.camera_fov);
    return true;
}

CamPose PoseOf(const CCam& cam) {
    return {cam.m_vecSource, cam.m_vecFront, cam.m_vecUp, cam.m_fFOV};
}

CamPose Blend(const CamPose& a, const CamPose& b, float t) {
    t = std::fmin(std::fmax(t, 0.f), 1.f);
    t = t * t * (3.f - 2.f * t); // ease in and out
    return {a.pos + (b.pos - a.pos) * t, Normalised(a.fwd + (b.fwd - a.fwd) * t, b.fwd),
            Normalised(a.up + (b.up - a.up) * t, b.up), a.fov + (b.fov - a.fov) * t};
}

void WritePose(CCam& cam, const CamPose& c) {
    CVector right = Normalised(Cross(c.fwd, c.up), CVector(1.f, 0.f, 0.f));
    cam.m_vecSource = c.pos;
    cam.m_vecFront = c.fwd;
    cam.m_vecUp = Normalised(Cross(right, c.fwd), CVector(0.f, 0.f, 1.f));
    cam.m_fFOV = c.fov;
}

float BlendProgress(float seconds) {
    if (seconds <= 0.f) return 1.f;
    return static_cast<float>(GetTickCount64() - g_cam.blendStart) / (seconds * 1000.f);
}

void SkateCameraProcessed(CCam* cam);
bool ReplayCameraPose(CamPose& out); // replays, below

// Called right after the game's active camera computed this frame's pose.
void OnCameraProcessed(CCam* cam) {
    if (cam != &TheCamera.m_aCams[TheCamera.m_nActiveCam]) return;
    if (g_testCamera.on) {
        WritePose(*cam, g_testCamera.pose);
        return;
    }
    if (CamPose replay; ReplayCameraPose(replay)) { // a replay shows: its camera
        WritePose(*cam, replay);
        return;
    }
    g_perf.Time(Perf::Camera, [&] { SkateCameraProcessed(cam); });
    if (g_bcam.weight > 0.f && g_bcam.have) WritePose(*cam, Blend(PoseOf(*cam), g_bcam.pose, g_bcam.weight));
}

void SkateCameraProcessed(CCam* cam) {
    switch (g_cam.phase) {
    case SkateCamera::Phase::Off:
        return;
    case SkateCamera::Phase::In:
    case SkateCamera::Phase::On: {
        CamPose skate;
        if (!g_skate.active || !SkatePose(skate)) return;
        CamPose out = skate;
        // Aiming: a small zoom, eased (user: "not very much zoom at all,
        // just to know instinctively you're aiming").
        float z = g_aim.zoom * g_aim.zoom * (3.f - 2.f * g_aim.zoom);
        out.fov *= 1.f - 0.1f * z;
        // Aiming: Skate's camera tips down and back up a few degrees as CJ
        // falls and lands (2026-10-10 trace: forward z -0.28 -> -0.24 ->
        // -0.29 over an ollie), dragging the crosshair's aim with it (user:
        // "momentum dragging it down"). While he aims its tilt only follows
        // slowly (a long hill still turns it), so the crosshair stays put.
        static float steadyPitch = 0.f;
        float pitch = std::asin(std::fmin(std::fmax(out.fwd.z, -1.f), 1.f));
        if (z <= 0.f) steadyPitch = pitch;
        else steadyPitch += (pitch - steadyPitch) * (1.f - std::exp(-CTimer::ms_fTimeStep / 50.f / 1.5f));
        if (z > 0.f) {
            float use = pitch + (steadyPitch - pitch) * z;
            CVector level = Normalised(CVector(out.fwd.x, out.fwd.y, 0.f), CVector(0.f, 1.f, 0.f));
            out.fwd = level * std::cos(use) + CVector(0.f, 0.f, std::sin(use));
        }
        // Skitching: the camera looks the car's way, turned about the skater
        // (user 2026-10-11: shuffling along a stopped car's bumper swung
        // Skate's camera round after the board's sideways motion).
        if (g_skitch.grab > 0.f && (g_skitch.carFwd.x != 0.f || g_skitch.carFwd.y != 0.f)) {
            float k = g_skitch.grab * g_skitch.grab * (3.f - 2.f * g_skitch.grab);
            float turn = std::atan2(g_skitch.carFwd.y, g_skitch.carFwd.x) - std::atan2(out.fwd.y, out.fwd.x);
            while (turn > kPi) turn -= 2.f * kPi;
            while (turn < -kPi) turn += 2.f * kPi;
            turn *= k;
            float c = std::cos(turn), s = std::sin(turn);
            auto spin = [&](const CVector& v) { return CVector(v.x * c - v.y * s, v.x * s + v.y * c, v.z); };
            const float* r = g_skate.pose.root;
            CVector pivot(r[12], r[13], out.pos.z);
            out.pos = pivot + spin(out.pos - pivot);
            out.fwd = spin(out.fwd);
            out.up = spin(out.up);
        }
        // Aiming: free aim dragged against the screen's side turns the camera
        // round the skater (UpdateAim keeps the turn; it pans back after RB).
        if (g_aim.camTurn != 0.f) {
            float c = std::cos(g_aim.camTurn), s = std::sin(g_aim.camTurn);
            auto spin = [&](const CVector& v) { return CVector(v.x * c - v.y * s, v.x * s + v.y * c, v.z); };
            const float* r = g_skate.pose.root;
            CVector pivot(r[12], r[13], out.pos.z);
            out.pos = pivot + spin(out.pos - pivot);
            out.fwd = spin(out.fwd);
            out.up = spin(out.up);
        }
        if (g_cam.phase == SkateCamera::Phase::In) {
            float t = BlendProgress(g_cfg.cameraBlendIn);
            if (t >= 1.f) g_cam.phase = SkateCamera::Phase::On;
            else out = Blend(PoseOf(*cam), skate, t);
        }
        WritePose(*cam, out);
        g_cam.last = out;
        g_cam.haveLast = true;
        if (g_aim.test && g_jitterTrace) { // tests (SK_JITTER_TRACE 1): every frame's skater and final camera, for smoothness
            const float* r = g_skate.pose.root;
            Log("J %llu %.4f %.4f %.4f %.4f %.4f %.4f %.5f %.5f %.5f %.5f %.5f %.5f %.2f %d %.2f %.3f", static_cast<unsigned long long>(g_skate.pose.tick),
                r[12], r[13], r[14], out.pos.x, out.pos.y, out.pos.z, out.fwd.x, out.fwd.y, out.fwd.z, out.up.x, out.up.y, out.up.z, out.fov,
                g_world.liveGeneration, g_aim.zoom, CTimer::ms_fTimeStep / 50.f);
        }
        return;
    }
    case SkateCamera::Phase::Out: {
        float t = BlendProgress(g_cfg.cameraBlendOut);
        if (t >= 1.f || !g_cam.haveLast) {
            g_cam.phase = SkateCamera::Phase::Off;
            return;
        }
        WritePose(*cam, Blend(g_cam.last, PoseOf(*cam), t));
        return;
    }
    }
}

// CCamera::Process calls the active CCam::Process at 0x52B90A (1.0 US). We
// take over that call, keeping whatever it called before (the game, or
// another mod that hooked it first).
using CamProcessFn = void(__thiscall*)(CCam*);
CamProcessFn g_camProcess = nullptr;

void __fastcall CamProcessHook(CCam* cam, void* /*edx*/) {
    g_camProcess(cam);
    OnCameraProcessed(cam);
}

bool HookCameraProcess() {
    constexpr uintptr_t at = 0x52B90A;
    auto* code = reinterpret_cast<uint8_t*>(at);
    if (code[0] != 0xE8) return false; // not the call we expect
    g_camProcess = reinterpret_cast<CamProcessFn>(at + 5 + *reinterpret_cast<int32_t*>(code + 1));
    DWORD protect;
    if (!VirtualProtect(code, 5, PAGE_EXECUTE_READWRITE, &protect)) return false;
    *reinterpret_cast<int32_t*>(code + 1) =
        static_cast<int32_t>(reinterpret_cast<uintptr_t>(&CamProcessHook) - (at + 5));
    VirtualProtect(code, 5, protect, &protect);
    FlushInstructionCache(GetCurrentProcess(), code, 5);
    return true;
}

bool g_cameraHooked = false;

void StartCamera() {
    if (!g_cfg.skateCamera || !g_cameraHooked) return;
    g_api.set_aspect_ratio(g_session, static_cast<float>(RsGlobal.maximumWidth) /
                                          std::fmax(1.f, static_cast<float>(RsGlobal.maximumHeight)));
    g_cam.phase = SkateCamera::Phase::In; // blends from the game's live camera
    g_cam.blendStart = GetTickCount64();
    g_cam.haveLast = false;
}

// `airborne`: CJ leaves mid-air, so the game camera looks down at the landing.
void StopCamera(bool blend, bool airborne) {
    if (g_cam.phase == SkateCamera::Phase::Off) return;
    if (!blend || !g_cam.haveLast) {
        g_cam.phase = SkateCamera::Phase::Off;
        return;
    }
    // Turn the game's follow camera to where the Skate camera looks, so the
    // blend back is short. Its look direction is
    // (-cos H cos V, -sin H cos V, sin V).
    const CVector& f = g_cam.last.fwd;
    CCam& cam = TheCamera.m_aCams[TheCamera.m_nActiveCam];
    cam.m_fHorizontalAngle = std::atan2(-f.y, -f.x);
    cam.m_fVerticalAngle = airborne ? -g_cfg.exitAirPitch * kPi / 180.f : std::asin(std::fmin(std::fmax(f.z, -1.f), 1.f));
    g_cam.phase = SkateCamera::Phase::Out;
    g_cam.blendStart = GetTickCount64();
}

// --------------------------------------------------------------- animation

// CJ's skeleton follows the skater: each San Andreas bone is fitted to its
// Skate counterpart by skate_ffi (sk_rig_*, after the mashup's soldier), and
// the result replaces the ped's bone matrices just before he renders. SA ped
// hierarchies keep world-space matrices (no local-space flag), which is what
// sk_rig_pose returns.
struct BoneMap {
    int id;            // San Andreas bone ID (ePedBones)
    const char* skate; // the Skate bone it follows
    int childId;       // bone at the end of its segment, -1 for none
    const char* skateChild;
};

// CJ's shared finger joints follow the wrist and curl into board grips.
constexpr BoneMap kBoneMap[] = {
    {1, "HIPS", 3, "SPINE"},
    {2, "HIPS", 3, "SPINE"},
    {3, "SPINE", 4, "SPINE2"},
    {4, "SPINE2", 5, "NECK"},
    {5, "NECK", -1, nullptr},
    {21, "RIGHTSHOULDER", 22, "RIGHTARM"},
    {22, "RIGHTARM", 23, "RIGHTFOREARM"},
    {23, "RIGHTFOREARM", 24, "RIGHTHAND"},
    {24, "RIGHTHAND", -1, nullptr},
    {31, "LEFTSHOULDER", 32, "LEFTARM"},
    {32, "LEFTARM", 33, "LEFTFOREARM"},
    {33, "LEFTFOREARM", 34, "LEFTHAND"},
    {34, "LEFTHAND", -1, nullptr},
    {41, "LEFTUPLEG", 42, "LEFTLEG"},
    {42, "LEFTLEG", 43, "LEFTFOOT"},
    {43, "LEFTFOOT", 44, "LEFTTOEBASE"},
    {44, "LEFTTOEBASE", -1, nullptr},
    {51, "RIGHTUPLEG", 52, "RIGHTLEG"},
    {52, "RIGHTLEG", 53, "RIGHTFOOT"},
    {53, "RIGHTFOOT", 54, "RIGHTTOEBASE"},
    {54, "RIGHTTOEBASE", -1, nullptr},
};

struct Rig {
    RpClump* clump = nullptr; // the clump it was set up for (clothes rebuild it)
    int bones = 0;
    bool ready = false;
    bool failedLogged = false;
    std::vector<float> matrices;
} g_rig;

// Inverse of an affine RW matrix, as 16 column-major floats.
void InverseColumns(const RwMatrix& m, float* out) {
    const RwV3d &a = m.right, &b = m.up, &c = m.at, &p = m.pos;
    RwV3d bc = {b.y * c.z - b.z * c.y, b.z * c.x - b.x * c.z, b.x * c.y - b.y * c.x};
    RwV3d ca = {c.y * a.z - c.z * a.y, c.z * a.x - c.x * a.z, c.x * a.y - c.y * a.x};
    RwV3d ab = {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    float det = a.x * bc.x + a.y * bc.y + a.z * bc.z;
    float k = std::fabs(det) > 1e-12f ? 1.f / det : 0.f;
    // Rows of the inverse rotation are bc, ca, ab (scaled); store as columns.
    float r[3][3] = {{bc.x * k, bc.y * k, bc.z * k}, {ca.x * k, ca.y * k, ca.z * k}, {ab.x * k, ab.y * k, ab.z * k}};
    for (int col = 0; col < 3; col++) {
        for (int row = 0; row < 3; row++) out[col * 4 + row] = r[row][col];
        out[col * 4 + 3] = 0.f;
    }
    for (int row = 0; row < 3; row++) out[12 + row] = -(r[row][0] * p.x + r[row][1] * p.y + r[row][2] * p.z);
    out[15] = 1.f;
}

// Each arm bone's bind pose in the skin's space: right/up/at axes and its
// position ([0] right arm ids 21-26, [1] left 31-36).
CVector g_bindArm[2][6][4];
CVector g_bindSpine[5][4]; // the same for the pelvis, spine, spine1, neck and head (ids 1-5)
CVector g_bindBone[64][4]; // every bone with an id under 64 (Hall of Meat's X-ray fits Skate's bones by them)
bool g_haveBindBone[64] = {};

void CaptureSoles(RpHAnimHierarchy* h, RpSkin* skin, RpGeometry* geometry);
void ApplyFootContacts(RwMatrix* pose, double poseTime, const float pushContact[2]);

bool SetupRig(CPlayerPed* ped) {
    RpClump* clump = ped->m_pRwClump;
    RpHAnimHierarchy* h = clump ? GetAnimHierarchyFromSkinClump(clump) : nullptr;
    RpAtomic* atomic = clump ? GetFirstAtomic(clump) : nullptr;
    RpSkin* skin = atomic ? RpSkinGeometryGetSkin(RpAtomicGetGeometry(atomic)) : nullptr;
    if (!h || !skin || h->numNodes <= 0) {
        Log("Rig: CJ has no skinned skeleton; he won't animate");
        return false;
    }
    const RwMatrix* toBone = RpSkinGetSkinToBoneMatrices(skin);
    int n = h->numNodes;
    // RW walks the nodes in order, pushing the parent for a branch and
    // popping back to it after a leaf.
    std::vector<int> parent(n);
    std::vector<int> stack;
    int current = -1;
    for (int i = 0; i < n; i++) {
        parent[i] = current;
        int flags = h->pNodeInfo[i].flags;
        if (flags & rpHANIMPUSHPARENTMATRIX) stack.push_back(current);
        if (flags & rpHANIMPOPPARENTMATRIX) {
            current = stack.empty() ? -1 : stack.back();
            if (!stack.empty()) stack.pop_back();
        } else {
            current = i;
        }
    }
    std::vector<SkRigBone> bones(n);
    int mapped = 0;
    // The chest bones on the shoulder joints (301 right, 302 left) hang off
    // the lower spine in SA's skeleton. They ride on the clavicles instead,
    // and skate_ffi turns them part way with the upper arms (shoulder
    // helpers), or the skin round the shoulders stretches.
    int rightClavicle = RpHAnimIDGetIndex(h, 21), leftClavicle = RpHAnimIDGetIndex(h, 31);
    for (int i = 0; i < n; i++) {
        SkRigBone& b = bones[i];
        b = SkRigBone{nullptr, nullptr, parent[i], -1, {}};
        int id = h->pNodeInfo[i].nodeID;
        int clavicle = id == 301 ? rightClavicle : id == 302 ? leftClavicle : -1;
        if (clavicle >= 0 && clavicle < i) b.parent = clavicle;
        InverseColumns(toBone[i], b.bind); // skin-to-bone inverted: the bone's bind pose
        if (int nid = h->pNodeInfo[i].nodeID; (nid >= 21 && nid <= 26) || (nid >= 31 && nid <= 36)) { // the arms' bind axes (ApplyGtaArms mirrors by them)
            int side = nid >= 31, k = nid - (side ? 31 : 21);
            for (int c = 0; c < 4; c++) g_bindArm[side][k][c] = CVector(b.bind[c * 4], b.bind[c * 4 + 1], b.bind[c * 4 + 2]);
        }
        if (int nid = h->pNodeInfo[i].nodeID; nid >= 1 && nid <= 5) { // the spine's (ApplyGtaSpine mirrors the minigun's stance by them)
            for (int c = 0; c < 4; c++) g_bindSpine[nid - 1][c] = CVector(b.bind[c * 4], b.bind[c * 4 + 1], b.bind[c * 4 + 2]);
        }
        if (int nid = h->pNodeInfo[i].nodeID; nid >= 0 && nid < 64) {
            for (int c = 0; c < 4; c++) g_bindBone[nid][c] = CVector(b.bind[c * 4], b.bind[c * 4 + 1], b.bind[c * 4 + 2]);
            g_haveBindBone[nid] = true;
        }
        for (const BoneMap& m : kBoneMap) {
            if (m.id != h->pNodeInfo[i].nodeID) continue;
            b.skate = m.skate;
            b.skate_child = m.skateChild;
            b.child = m.childId >= 0 ? RpHAnimIDGetIndex(h, m.childId) : -1;
            mapped++;
        }
    }
    if (!Check(g_api.rig_setup(g_session, bones.data(), static_cast<uint32_t>(n), g_cfg.rigFacing), "sk_rig_setup")) return false;
    CaptureSoles(h, skin, RpAtomicGetGeometry(atomic));
    g_rig.clump = clump;
    g_rig.bones = n;
    g_rig.ready = true;
    g_rig.failedLogged = false;
    g_rig.matrices.resize(static_cast<size_t>(n) * 16);
    Check(g_api.rig_tuning(g_session, g_cfg.elbowFollow, g_cfg.shoulderFollow), "sk_rig_tuning");
    float q[4] = {0.f, 0.f, 0.f, 1.f};
    g_api.rig_facing(g_session, q);
    Log("Rig: %d bones, %d follow the skater; facing quaternion %.3f %.3f %.3f %.3f", n, mapped, q[0], q[1], q[2], q[3]);
    Log("Rig body: fat %.3f muscle %.3f", CStats::GetStatValue(21), CStats::GetStatValue(23));
    if (ped->m_pPlayerData && ped->m_pPlayerData->m_pPedClothesDesc) {
        const auto& clothes = *ped->m_pPlayerData->m_pPedClothesDesc;
        Log("Rig clothes body: fat %.3f muscle %.3f torso model %08x texture %08x", clothes.m_fFatStat, clothes.m_fMuscleStat,
            clothes.m_anModelKeys[0], clothes.m_anTextureKeys[0]);
    }
    // Opt-in dump of the actual merged first atomic, not an assumed archive asset.
    if (const char* path = std::getenv("SK_RIG_MESH_FILE")) {
        if (FILE* f = std::fopen(path, "w")) {
            auto* geometry = RpAtomicGetGeometry(atomic);
            const auto* vertices = RpMorphTargetGetVertices(RpGeometryGetMorphTarget(geometry, 0));
            const auto* weights = RpSkinGetVertexBoneWeights(skin);
            const auto* indices = RpSkinGetVertexBoneIndices(skin);
            for (int i = 0; i < n; ++i) {
                std::fprintf(f, "bone,%d,%d,%d", i, h->pNodeInfo[i].nodeID, bones[i].parent);
                for (float v : bones[i].bind) std::fprintf(f, ",%.9g", v);
                std::fprintf(f, "\n");
            }
            for (int i = 0; vertices && weights && indices && i < RpGeometryGetNumVertices(geometry); ++i) {
                const auto& v = vertices[i]; const auto& w = weights[i];
                std::fprintf(f, "vertex,%d,%.9g,%.9g,%.9g,%u,%.9g,%.9g,%.9g,%.9g\n", i, v.x, v.y, v.z, indices[i], w.w0, w.w1, w.w2, w.w3);
            }
            std::fclose(f);
        }
    }
    for (int i = 0; i < n; i++) {
        const SkRigBone& b = bones[i];
        Log("  bone %2d id %3d parent %2d %-14s bind at %6.3f %6.3f %6.3f", i, h->pNodeInfo[i].nodeID, b.parent,
            b.skate ? b.skate : "-", b.bind[12], b.bind[13], b.bind[14]);
    }
    return true;
}

// Turns v about the unit axis k (cos c, sin s of the angle).
CVector TurnAbout(const CVector& v, const CVector& k, float c, float s) {
    return v * c + Cross(k, v) * s + k * (Dot(k, v) * (1.f - c));
}

// Turns world-space bones about `pivot` by `weight` of the turn taking the
// unit vector `from` onto `to` (axes and positions; -1 entries skipped).
void TurnBones(RwMatrix* m, const int* bones, int count, const CVector& pivot, const CVector& from, const CVector& to, float weight) {
    CVector axis = Cross(from, to);
    float s = axis.Magnitude(), c = Dot(from, to);
    if (s < 1e-5f) return;
    float angle = std::atan2(s, c) * weight, ca = std::cos(angle), sa = std::sin(angle);
    CVector k = axis * (1.f / s);
    auto turn = [&](RwV3d& v) {
        CVector r = TurnAbout(CVector(v.x, v.y, v.z), k, ca, sa);
        v = {r.x, r.y, r.z};
    };
    for (int i = 0; i < count; i++) {
        if (bones[i] < 0) continue;
        RwMatrix& b = m[bones[i]];
        turn(b.right);
        turn(b.up);
        turn(b.at);
        CVector p = TurnAbout(CVector(b.pos.x, b.pos.y, b.pos.z) - pivot, k, ca, sa) + pivot;
        b.pos = {p.x, p.y, p.z};
    }
}

// One axis of a bone matrix: 0/1/2 = right/up/at, +3 = the negated one.
CVector BoneAxis(const RwMatrix& b, int axis) {
    const RwV3d& v = axis % 3 == 0 ? b.right : axis % 3 == 1 ? b.up : b.at;
    return CVector(v.x, v.y, v.z) * (axis >= 3 ? -1.f : 1.f);
}

// Turns world-space bones about `pivot` round the unit `axis` by `angle` radians.
void TurnBonesAbout(RwMatrix* m, const int* bones, int count, const CVector& pivot, const CVector& axis, float angle) {
    if (std::fabs(angle) < 1e-5f) return;
    float ca = std::cos(angle), sa = std::sin(angle);
    auto turn = [&](RwV3d& v) {
        CVector r = TurnAbout(CVector(v.x, v.y, v.z), axis, ca, sa);
        v = {r.x, r.y, r.z};
    };
    for (int i = 0; i < count; i++) {
        if (bones[i] < 0) continue;
        RwMatrix& b = m[bones[i]];
        turn(b.right);
        turn(b.up);
        turn(b.at);
        CVector p = TurnAbout(CVector(b.pos.x, b.pos.y, b.pos.z) - pivot, axis, ca, sa) + pivot;
        b.pos = {p.x, p.y, p.z};
    }
}

// The angle (radians) turning `from` onto `to` round the unit `axis`, both
// seen across the axis.
float AngleAbout(const CVector& from, const CVector& to, const CVector& axis) {
    CVector a = from - axis * Dot(from, axis), b = to - axis * Dot(to, axis);
    return std::atan2(Dot(Cross(a, b), axis), Dot(a, b));
}

// Which hand axes the gun's barrel and top run along (BoneAxis numbers;
// SK_GUN_AXIS / SK_GUN_UP override them for test photos).
// Side-on test photos (2026-10-10, aim-axis.txt): +z up holds the pistol
// and shotgun upright; +y laid them on their side, -z upside down.
int g_gunAxis = 0, g_gunUp = 2;

// The same hold in the left hand, in its own axes: the hands are mirror
// images, so x (barrel) and y (palm) keep their meaning and z turns over
// (GTA draws the left hand's gun turned half round its barrel). Upright is
// +z in the right hand, -z in the left; palm down is -y in both.
int MirrorAxis(int axis) {
    return axis % 3 == 2 ? (axis + 3) % 6 : axis;
}

// Guns held "gangster style": turned on their side, the top in toward his
// chest, palm down (user 2026-10-10: the left hand's pistol was right, the
// right hand's lay the other way). Long guns stay upright.
bool Gangster(int type) {
    switch (type) {
    case WEAPONTYPE_PISTOL: case WEAPONTYPE_PISTOL_SILENCED:
    // User 2026-10-11: the UZI, the Tec-9 and the sawn-off too, as the pistols.
    case WEAPONTYPE_MICRO_UZI: case WEAPONTYPE_TEC9: case WEAPONTYPE_SAWNOFF:
        return true;
    default:
        return false;
    }
}

// One-handed guns whose reload is shown on the board: GTA's own reload
// animation for the gun, its arms put on his riding pose (GtaArms; user
// 2026-10-11: "just take the animation from the in game animation").
// akimbo: how far across his front (past his chest's forward line) each arm
// can point and fire its gun (user 2026-10-11: 60 was short, "maybe 15-20
// degrees extra", across the front only; round behind is the gun's own side)
// (2026-10-12: now from his chest as turned to aim; the 78 deg the user
// saw clean was from the riding chest, ~40 deg across the turned one: at 75
// across the turned chest the arm passed 2 cm from his spine.)
constexpr float kTwinAcross = 45.f * kPi / 180.f;
// ...and round behind him on its own side (back over its own shoulder).
// Both measured from his chest as it's turned to aim (user 2026-10-12, Tec-9s
// after a revert put the target behind him: from the riding chest the right
// arm stayed 77 deg across his front while the chest had turned the other way).
constexpr float kTwinBack = 170.f * kPi / 180.f;
// Near straight behind, the akimbo chest keeps turning the way it is (the
// target's angle flips +-180 there: the chest and arms swung across him).
constexpr float kTwinKeepTurn = 150.f * kPi / 180.f;

// An angle put in (-pi, pi].
float WrapPi(float a) {
    while (a > kPi) a -= 2.f * kPi;
    while (a <= -kPi) a += 2.f * kPi;
    return a;
}

constexpr float kTwinArmRate = 6.f;                 // rad/s an akimbo arm swings round his chest at most
constexpr float kTwinChoiceHold = 20.f * kPi / 180.f; // how much nearer the other limit must be to change to it

// Akimbo arms, in each arm's own angle round his chest as turned to aim
// (+ across his front, - round its own side): an arm points anywhere from
// kTwinBack round its own side to kTwinAcross across. `yaw` (+left, from the
// riding chest) within that: its angle; past it, the nearer limit (`choice`
// 1 across, 2 back keeps the last one until the other is kTwinChoiceHold
// nearer). Kept in that range and moved along it (AimBody), an arm changing
// sides sweeps round his front, never through him (user 2026-10-12: after a
// revert "CJs arms typically go through his body").
float TwinArmAngle(float yaw, float armSide, int& choice) {
    float r = WrapPi(yaw - g_aim.chestTurn) * armSide;
    if (r <= kTwinAcross && r >= -kTwinBack) {
        choice = 0;
        return r;
    }
    float rr = r < 0.f ? r + 2.f * kPi : r; // between the limits, counted round across his front
    float mid = (kTwinAcross + 2.f * kPi - kTwinBack) * 0.5f;
    bool back = choice == 2 ? rr > mid - kTwinChoiceHold : choice == 1 ? rr > mid + kTwinChoiceHold : rr > mid;
    choice = back ? 2 : 1;
    return back ? -kTwinBack : kTwinAcross;
}

// Whether the arm on `armSide` can point at `yaw` (it fires only then).
bool TwinArmReaches(float yaw, float armSide) {
    float r = WrapPi(yaw - g_aim.chestTurn) * armSide;
    return r <= kTwinAcross && r >= -kTwinBack;
}
constexpr float kGangsterRoll = 60.f * kPi / 180.f; // how far in from upright a gangster-style gun's top is turned (GTA's dual-wield hold)
constexpr int kReloadAnim = 226; // every weapon anim group's reload (ANIM_COLT45_COLT45_RELOAD, ANIM_SAWNOFF_SAWNOFF_RELOAD, ...)

// The reload animation UpdateAim started fades out and removes itself.
void EndReloadAnim(CPed* ped) {
    if (!ped || !ped->m_pRwClump) return;
    CAnimBlendAssociation* anim = RpAnimBlendClumpGetAssociation(ped->m_pRwClump, static_cast<unsigned>(kReloadAnim));
    if (!anim) return;
    anim->m_bFreezeLastFrame = 1; // ANIMATION_IS_BLEND_AUTO_REMOVE
    // GTA's SetBlendTo(target, rate) sets the delta to (target - now) x rate:
    // a negative rate faded it back IN, and the reload's last frame stayed on
    // him for good (test 2026-10-11: the long guns' carry, GTA's pose, held
    // the gun up over his head after any reload).
    anim->SetBlendTo(0.f, 8.f);
}

bool ReloadAnimated(int type) {
    switch (type) {
    case WEAPONTYPE_SAWNOFF: case WEAPONTYPE_MICRO_UZI: case WEAPONTYPE_TEC9:
    case WEAPONTYPE_PISTOL: case WEAPONTYPE_PISTOL_SILENCED: case WEAPONTYPE_M4: // user 2026-10-11: pistols and the M4 too
    case WEAPONTYPE_DESERT_EAGLE: case WEAPONTYPE_MP5: case WEAPONTYPE_AK47:   // user 2026-10-11: the Desert Eagle, then the MP5 and AK as the M4
        return true;
    default:
        return false;
    }
}

// GTA's two-handed guns (CWeapon::IsType2Handed), and how far along the
// barrel from the grip the other hand holds each (m, from test photos).
bool TwoHanded(int type) {
    switch (type) {
    case WEAPONTYPE_M4: case WEAPONTYPE_AK47: case WEAPONTYPE_SPAS12: case WEAPONTYPE_SHOTGUN:
    case WEAPONTYPE_SNIPERRIFLE: case WEAPONTYPE_FTHROWER: case WEAPONTYPE_COUNTRYRIFLE:
    case WEAPONTYPE_MP5: // user 2026-10-11: held as the M4 (GTA's own MP5 hold is two-handed too)
        return true;
    default:
        return false;
    }
}

// Guns that work across his body, toward the side away from the hand on
// the grip: the long guns (from the far shoulder) and the minigun (GTA's
// stance points it ~77 deg to the side of his chest away from the gun hand:
// test 2026-10-11). They change over when the target crosses that way.
bool TwoHanded(int type);
bool CrossBody(int type) {
    return TwoHanded(type) || type == WEAPONTYPE_MINIGUN;
}

// The guns that change hands to aim at whichever side the target is on
// (user 2026-10-10: the pistol first, then the silenced pistol; then "should
// happen automatically" for all guns): the long guns change shoulders. The
// other one-handed guns join as each one's hold is checked.
bool SwapsHands(int type) {
    // The gangster-style one-handed guns, the long guns, and the Desert Eagle
    // (user 2026-10-11: its own hand-over, after the pistol's; held upright).
    return Gangster(type) || TwoHanded(type) || type == WEAPONTYPE_DESERT_EAGLE || type == WEAPONTYPE_MINIGUN; // the minigun: its stance mirrored
}

// Guns whose kick after each shot is GTA's own fire animation's (user
// 2026-10-11, the Desert Eagle: "the recoil ... taken from base game SA").
bool RecoilAnimated(int type) {
    return type == WEAPONTYPE_DESERT_EAGLE;
}

// Throwables (user 2026-10-11: "tossing grenades ... while riding"): GTA's
// thrown weapons (slot 8).
bool Throwable(int type) {
    return type == WEAPONTYPE_GRENADE || type == WEAPONTYPE_TEARGAS || type == WEAPONTYPE_MOLOTOV || type == WEAPONTYPE_SATCHEL_CHARGE;
}

// A shot's line that hit a vehicle: does it go on into someone in it? (User
// 2026-10-13: people in cars and on bikes couldn't be shot "through the
// windshield as usual". GTA's own CheckForShootingVehicleOccupant, 0x73F480,
// never swapped: the line's hit on the car reports surface 0, piece 255,
// not glass.) A car's people are hit through its windows: their head, neck,
// upper chest and shoulders (above the doors); a bike's or quad's rider
// anywhere. The first one along the line within 3 m past where it met the
// vehicle, the line within each part's radius; the hit moved onto them.
bool ShotIntoOccupant(CVehicle* v, const CVector& start, const CVector& end, CColPoint& hit, CEntity*& victim) {
    if (!v) return false;
    bool open = v->m_nVehicleClass == VEHICLE_BIKE || v->m_nVehicleClass == VEHICLE_BMX || v->m_nVehicleClass == VEHICLE_QUAD;
    CVector dir = end - start;
    float len = dir.Magnitude();
    if (len < 1e-3f) return false;
    dir = dir * (1.f / len);
    float entry = Dot(hit.m_vecPoint - start, dir);
    struct Part { unsigned bone; float radius; unsigned char piece; };
    static const Part kWindow[] = {{8, 0.16f, 9}, {5, 0.12f, 9}, {4, 0.2f, 3}, {22, 0.1f, 6}, {32, 0.1f, 5}};  // head, neck, upper chest, shoulders
    static const Part kRider[] = {{8, 0.16f, 9}, {4, 0.2f, 3}, {3, 0.2f, 3}, {1, 0.2f, 4}, {22, 0.1f, 6}, {32, 0.1f, 5},
                                  {23, 0.09f, 6}, {33, 0.09f, 5}, {51, 0.11f, 8}, {41, 0.11f, 7}, {52, 0.09f, 8}, {42, 0.09f, 7}};
    const Part* parts = open ? kRider : kWindow;
    int count = open ? static_cast<int>(std::size(kRider)) : static_cast<int>(std::size(kWindow));
    CPed* best = nullptr;
    float bestAlong = 1e9f;
    CVector bestPoint;
    unsigned char bestPiece = 0;
    auto test = [&](CPed* p) {
        if (!p || !p->m_pRwClump) return;
        for (int k = 0; k < count; k++) {
            RwV3d b{};
            p->GetBonePosition(b, parts[k].bone, true);
            CVector c(b.x, b.y, b.z);
            float along = Dot(c - start, dir);
            if (along < entry - 0.3f || along > entry + 3.f || along > len) continue; // in the vehicle, past where the line met it
            CVector nearest = start + dir * along;
            if ((c - nearest).Magnitude() > parts[k].radius || along >= bestAlong) continue;
            best = p, bestAlong = along, bestPoint = nearest, bestPiece = parts[k].piece;
        }
    };
    test(v->m_pDriver);
    for (int i = 0; i < 8 && i < v->m_nMaxPassengers; i++) test(v->m_apPassengers[i]);
    if (!best) return false;
    victim = best;
    hit.m_vecPoint = bestPoint;
    hit.m_vecNormal = dir * -1.f;
    hit.m_nPieceTypeB = bestPiece;
    return true;
}

// Skitching, one hand is on the car (user 2026-10-13: as in a car or on a
// bike, only one-handed weapons; the thrown ones too): no long guns, no
// minigun, no rocket launchers.
bool SkitchWeaponOk(int type) {
    return !TwoHanded(type) && type != WEAPONTYPE_MINIGUN && type != WEAPONTYPE_RLAUNCHER && type != WEAPONTYPE_RLAUNCHER_HS;
}

// Guns that don't aim with the arm: thrown ones (GTA's throw animation
// throws), the detonator, and the minigun (GTA's own two-handed hip hold,
// turned onto the aim: MinigunAim).
bool ArmAims(int type) {
    return !Throwable(type) && type != WEAPONTYPE_DETONATOR && type != WEAPONTYPE_MINIGUN;
}

// The side of his body a gun in this hand works toward (+1 his left, -1
// his right): a one-handed gun its own hand's side, a long gun (across his
// chest from the far shoulder) the other.
float WorkSide(int type, int hand) {
    return (CrossBody(type) ? 1.f : -1.f) * (hand == 1 ? -1.f : 1.f);
}

// How far round from his riding chest's front a gun can point (user
// 2026-10-10, option 2): a one-handed gun anywhere on its hand's side, round
// behind him too (user: a target running round on that side is followed;
// one crossing over changes hands first); a long gun only so far across his
// chest. Radians.
float MostReach(int type) {
    return (CrossBody(type) ? 120.f : 200.f) * kPi / 180.f;
}

// How far round to the OTHER side of his chest (across him) a target still
// counts as across rather than round behind: long guns 90 deg; one-handed
// 150 (user 2026-10-13: a one-handed gun keeps its hand within 30 deg of
// his way of travel, which is 90 deg off his chest: up to 120 across).
float AcrossMost(int type) {
    return (CrossBody(type) ? 90.f : 150.f) * kPi / 180.f;
}

// The angle (radians, +left) from his riding chest's front round to p.
float ChestYaw(const CVector& p) {
    const CVector up(0.f, 0.f, 1.f);
    CVector h = p - g_aim.chestPos;
    h.z = 0.f;
    return AngleAbout(Normalised(Cross(up, g_aim.chestRight), CVector(0.f, 1.f, 0.f)), h, up);
}

// How far (radians, flat) p is off his way of travel: the board's velocity,
// or standing still the board's line, the end nearer p.
float OffTravel(const CVector& p) {
    const float* v = g_skate.pose.velocity;
    CVector travel(v[0], v[1], 0.f), to = p - g_aim.chestPos;
    to.z = 0.f;
    if (travel.Magnitude() < 0.5f) {
        travel = CVector(g_aim.chestRight.x, g_aim.chestRight.y, 0.f);
        if (Dot(travel, to) < 0.f) travel = travel * -1.f;
    }
    if (to.Magnitude() < 0.01f || travel.Magnitude() < 0.01f) return kPi;
    return std::acos(std::clamp(Dot(Normalised(to, travel), Normalised(travel, to)), -1.f, 1.f));
}

// That angle counted round toward the side `work` (a point a little over
// the other side behind him counts on round, past straight behind).
float ReachAngle(const CVector& p, float work) {
    float reach = ChestYaw(p) * work;
    return reach < -AcrossMost(g_aim.weapon) ? reach + 2.f * kPi : reach;
}

// Whether a lock on p could be held: the gun goes to whichever hand (or
// shoulder) suits p's side, so it's how far round p is that way.
bool Lockable(const CVector& p) {
    return !g_aim.haveChest || std::fabs(ChestYaw(p)) <= MostReach(g_aim.weapon);
}

float ForegripReach(int type) {
    switch (type) {
    case WEAPONTYPE_SHOTGUN: return 0.42f;
    case WEAPONTYPE_SPAS12: return 0.36f;
    case WEAPONTYPE_SNIPERRIFLE: case WEAPONTYPE_COUNTRYRIFLE: return 0.40f;
    case WEAPONTYPE_FTHROWER: return 0.30f;
    // "Gun N underside" test 2026-10-11: the AK's magazine runs to 0.38 m
    // (its handguard 0.40-0.70), the MP5's to 0.28 (handguard from 0.30).
    case WEAPONTYPE_AK47: return 0.48f;
    case WEAPONTYPE_MP5: return 0.34f;
    default: return 0.36f; // M4 (at 0.30 the hand held the magazine)
    }
}

// The gun model's own shape, in the gun's (= the right hand's) frame: its
// vertices, read once per model (user 2026-10-11: the off hand didn't touch
// the shotguns' pumps; measured, not guessed, as the skitch hand on a car).
struct GunShape {
    int model = -1;
    std::vector<CVector> points;
    std::vector<CVector> tris; // its triangles, 3 corners each
};
GunShape g_gunShape;

// Not the flash part (`flash`, the ped's gunflash frame): its quads stand
// out in front of the muzzle and well above and below the barrel (test
// 2026-10-11: they tilted the AK's barrel line, BoreOf, and the gun went up
// over his head; the M4's too, less).
const std::vector<CVector>& GunPoints(RwObject* weapon, int model, RwFrame* flash) {
    if (g_gunShape.model == model) return g_gunShape.points;
    g_gunShape.model = model;
    g_gunShape.points.clear();
    g_gunShape.tris.clear();
    auto* clump = reinterpret_cast<RpClump*>(weapon);
    if (!clump) return g_gunShape.points;
    struct Walk {
        RwFrame* root;
        GunShape* out;
        RwFrame* flash;
    } walk{RpClumpGetFrame(clump), &g_gunShape, flash};
    RpClumpForAllAtomics(clump, [](RpAtomic* atomic, void* data) -> RpAtomic* {
        auto* w = static_cast<Walk*>(data);
        RpGeometry* geo = RpAtomicGetGeometry(atomic);
        if (!geo || geo->numMorphTargets < 1) return atomic;
        if (w->flash && RpAtomicGetFrame(atomic) == w->flash) return atomic;
        const RwV3d* v = RpMorphTargetGetVertices(RpGeometryGetMorphTarget(geo, 0));
        size_t first = w->out->points.size();
        for (int i = 0; v && i < RpGeometryGetNumVertices(geo); i++) {
            CVector p(v[i].x, v[i].y, v[i].z);
            for (RwFrame* f = RpAtomicGetFrame(atomic); f && f != w->root; f = RwFrameGetParent(f)) {
                const RwMatrix* m = RwFrameGetMatrix(f); // up to the clump's frame
                p = CVector(m->pos.x, m->pos.y, m->pos.z) + CVector(m->right.x, m->right.y, m->right.z) * p.x +
                    CVector(m->up.x, m->up.y, m->up.z) * p.y + CVector(m->at.x, m->at.y, m->at.z) * p.z;
            }
            w->out->points.push_back(p);
        }
        size_t count = w->out->points.size() - first;
        for (int t = 0; v && geo->triangles && t < geo->numTriangles; t++) {
            const RwUInt16* k = geo->triangles[t].vertIndex;
            if (k[0] >= count || k[1] >= count || k[2] >= count) continue;
            for (int c = 0; c < 3; c++) w->out->tris.push_back(w->out->points[first + k[c]]);
        }
        return atomic;
    }, &walk);
    return g_gunShape.points;
}

// The gun's underside (lowest z, gun space) and its middle (y) at `x` along
// the barrel: where a palm under it touches. Cut from its triangles (the
// vertices alone are sparse: a pump's long flat faces have none along them,
// and the lowest vertex within 3 cm put the front hand on the pump's lowest
// corner, below the face it held). The middle is that of what's within 1 cm
// of the bottom.
bool GunUnderside(const std::vector<CVector>& points, float x, float& y, float& z) {
    const std::vector<CVector>& t = g_gunShape.tris;
    if (&points == &g_gunShape.points && !t.empty()) {
        std::vector<CVector> cut;
        for (size_t i = 0; i + 2 < t.size(); i += 3) {
            for (int e = 0; e < 3; e++) {
                const CVector &a = t[i + e], &b = t[i + (e + 1) % 3];
                if ((a.x - x) * (b.x - x) > 0.f || a.x == b.x) continue;
                float s = (x - a.x) / (b.x - a.x);
                cut.push_back(a + (b - a) * s);
            }
        }
        if (!cut.empty()) {
            float lo = 1e9f, yMin = 1e9f, yMax = -1e9f;
            for (const CVector& p : cut) lo = std::fmin(lo, p.z);
            for (const CVector& p : cut) {
                if (p.z > lo + 0.01f) continue;
                yMin = std::fmin(yMin, p.y), yMax = std::fmax(yMax, p.y);
            }
            z = lo, y = (yMin + yMax) * 0.5f;
            return true;
        }
    }
    float lo = 1e9f, yMin = 1e9f, yMax = -1e9f;
    for (const CVector& p : points) {
        if (std::fabs(p.x - x) > 0.03f) continue;
        lo = std::fmin(lo, p.z);
        yMin = std::fmin(yMin, p.y), yMax = std::fmax(yMax, p.y);
    }
    if (lo > 1e8f) return false;
    z = lo, y = (yMin + yMax) * 0.5f;
    return true;
}

// How wide (y) the gun is at `x`, within `depth` of its underside: the
// forend's width there, for where the front hand's palm and fingers go.
float GunWidth(float x, float depth) {
    float y, z;
    if (!GunUnderside(g_gunShape.points, x, y, z)) return 0.f;
    const std::vector<CVector>& t = g_gunShape.tris;
    float yMin = 1e9f, yMax = -1e9f;
    for (size_t i = 0; i + 2 < t.size(); i += 3) {
        for (int e = 0; e < 3; e++) {
            const CVector &a = t[i + e], &b = t[i + (e + 1) % 3];
            if ((a.x - x) * (b.x - x) > 0.f || a.x == b.x) continue;
            CVector p = a + (b - a) * ((x - a.x) / (b.x - a.x));
            if (p.z > z + depth) continue;
            yMin = std::fmin(yMin, p.y), yMax = std::fmax(yMax, p.y);
        }
    }
    return yMax > yMin ? yMax - yMin : 0.f;
}

// The shotguns' pump / forend, from the model (gun space). False for other
// guns (their foregrip stays at ForegripReach). "Gun N underside" test log
// 2026-10-11 (cut from the triangles): the pump shotgun's pump is 4.5 cm
// wide from 0.38 to 0.48 m, the magazine tube in front of it 2.1 cm (the
// old vertex sampling put the hand at 0.47-0.55, on the pump's front edge
// and the tube); the SPAS's forend 3.6-4.2 cm wide from its rear lip (the
// lowest, at 0.33-0.34) to 0.50.
bool PumpOf(int type, CVector& p) {
    if (type != WEAPONTYPE_SHOTGUN && type != WEAPONTYPE_SPAS12) return false;
    if (g_gunShape.model != type || g_gunShape.points.empty()) return false;
    if (type == WEAPONTYPE_SHOTGUN) {
        // The pump: the longest stretch at least 3.5 cm wide, the hand at its
        // middle (the widest single cut, 5 cm at 0.30 m, is the receiver's
        // end: the hand went there, test 2026-10-11).
        float bestFrom = 0.f, bestTo = -1.f, from = -1.f;
        for (float x = 0.30f; x <= 0.61f; x += 0.01f) {
            bool wide = x <= 0.60f && GunWidth(x, 0.02f) >= 0.035f;
            if (wide && from < 0.f) from = x;
            if (!wide && from >= 0.f) {
                if (x - from > bestTo - bestFrom) bestFrom = from, bestTo = x - 0.01f;
                from = -1.f;
            }
        }
        if (bestTo < bestFrom) return false;
        float y, z, x = (bestFrom + bestTo) * 0.5f;
        if (!GunUnderside(g_gunShape.points, x, y, z)) return false;
        p = CVector(x, y, z);
        return true;
    }
    float from = 0.30f, to = 0.42f;
    float bestZ = 1e9f;
    for (float x = from; x <= to + 1e-4f; x += 0.01f) {
        float y, z;
        if (GunUnderside(g_gunShape.points, x, y, z) && z < bestZ) bestZ = z, p = CVector(x, y, z);
    }
    if (bestZ > 1e8f) return false;
    // The SPAS's lowest there is the forend's rear lip (user 2026-10-11: the
    // hand goes on the handguard "just past the rear side pump lip", as a
    // real shooter's): the palm's middle 6 cm in front of it, under the
    // forend there.
    if (type == WEAPONTYPE_SPAS12) {
        float y, z;
        if (!GunUnderside(g_gunShape.points, p.x + 0.06f, y, z)) return false;
        p = CVector(p.x + 0.06f, y, z);
    }
    return true;
}

// The way a long gun's barrel really runs, in the gun's (right hand's)
// frame: GTA's models sit tilted in the hand (the shotgun ~10-13 deg up), so
// aiming the hand's +x pointed the barrel above the target. The line through
// the middles (top and bottom, side to side) of the front 40% of the model.
// Where the model has a flash part, the way it faces is the barrel's (test
// 2026-10-11: the line through the front 40% ran through the short MP5's
// magazine and front sight, 62 deg up, and the gun was held at his hip
// pointing down).
bool FlashOf(CPed* ped, int weapon, CVector& out, CVector* along = nullptr);
bool g_boreFromShape = false; // tests: the shape's line even where there's a flash part
bool BoreOf(int type, CVector& bore) {
    CVector flashAt, along;
    if (!g_boreFromShape && FlashOf(g_skate.ped, type, flashAt, &along)) {
        bore = along;
        return true;
    }
    if (g_gunShape.model != type || g_gunShape.points.empty()) return false;
    float maxX = -1e9f;
    for (const CVector& p : g_gunShape.points) maxX = std::fmax(maxX, p.x);
    if (maxX < 0.3f) return false;
    float sx = 0.f, sy = 0.f, sz = 0.f, sxx = 0.f, sxy = 0.f, sxz = 0.f;
    int n = 0;
    for (float x = maxX * 0.6f; x <= maxX - 0.02f; x += 0.02f) {
        float lo = 1e9f, hi = -1e9f, yl = 1e9f, yh = -1e9f;
        for (const CVector& p : g_gunShape.points) {
            if (std::fabs(p.x - x) > 0.01f) continue;
            lo = std::fmin(lo, p.z), hi = std::fmax(hi, p.z), yl = std::fmin(yl, p.y), yh = std::fmax(yh, p.y);
        }
        if (lo > 1e8f) continue;
        float y = (yl + yh) * 0.5f, z = (lo + hi) * 0.5f;
        sx += x, sy += y, sz += z, sxx += x * x, sxy += x * y, sxz += x * z, n++;
    }
    float d = n * sxx - sx * sx;
    if (n < 4 || std::fabs(d) < 1e-6f) return false;
    bore = Normalised(CVector(1.f, (n * sxy - sx * sy) / d, (n * sxz - sx * sz) / d), CVector(1.f, 0.f, 0.f));
    return true;
}

// As AlignHand, with a direction in the hand's frame (`local`) put along
// `dir` instead of one of its axes.
void AlignHandAlong(RwMatrix* m, const int* grip, int count, const CVector& local, int topAxis, const CVector& dir, const CVector& top, float weight) {
    if (weight <= 0.f) return;
    const RwMatrix& b = m[grip[0]];
    CVector H(b.pos.x, b.pos.y, b.pos.z);
    CVector now = CVector(b.right.x, b.right.y, b.right.z) * local.x + CVector(b.up.x, b.up.y, b.up.z) * local.y +
                  CVector(b.at.x, b.at.y, b.at.z) * local.z;
    TurnBones(m, grip, count, H, Normalised(now, dir), dir, weight);
    CVector have = BoneAxis(m[grip[0]], topAxis), want = Normalised(top - dir * Dot(top, dir), have);
    have = Normalised(have - dir * Dot(have, dir), want);
    TurnBones(m, grip, count, H, have, want, weight);
}

// A point in the gun's frame, in the world, on the hand it's drawn on (the
// left hand's gun is turned half round its barrel and shifted: DrawHeldGun).
CVector GunToWorld(const RwMatrix& hand, bool left, CVector o) {
    if (left) o = CVector(o.x + 0.04f, -(o.y - 0.05f), -o.z);
    return CVector(hand.pos.x, hand.pos.y, hand.pos.z) + CVector(hand.right.x, hand.right.y, hand.right.z) * o.x +
           CVector(hand.up.x, hand.up.y, hand.up.z) * o.y + CVector(hand.at.x, hand.at.y, hand.at.z) * o.z;
}

// The rear end of a long gun's model (gun space): the middle of what's within
// 3 cm of its rearmost point, the butt plate. 2: a stock behind the grip to
// brace in the shoulder (pump shotgun, AR: ~0.27 m); 1: none (the SPAS's
// stock is folded over the top: its rear is the receiver's end, at the
// hand); 0: the shape isn't read.
int ButtOf(int type, CVector& butt) {
    if (g_gunShape.model != type || g_gunShape.points.empty()) return 0;
    float minX = 1e9f;
    for (const CVector& p : g_gunShape.points) minX = std::fmin(minX, p.x);
    float yl = 1e9f, yh = -1e9f, zl = 1e9f, zh = -1e9f;
    for (const CVector& p : g_gunShape.points) {
        if (p.x > minX + 0.03f) continue;
        yl = std::fmin(yl, p.y), yh = std::fmax(yh, p.y), zl = std::fmin(zl, p.z), zh = std::fmax(zh, p.z);
    }
    butt = CVector(minX, (yl + yh) * 0.5f, (zl + zh) * 0.5f);
    return minX < -0.1f ? 2 : 1;
}

// Where a braced stock's butt sits: the shoulder pocket, in front of the
// shoulder joint and a little in and down from it (user 2026-10-11: the
// stock goes in the shoulder of the hand on the grip). A gun with no stock
// to brace has its rear end kStocklessGap in front of it.
constexpr float kPocketFwd = 0.07f, kPocketIn = 0.03f, kPocketDown = 0.03f, kStocklessGap = 0.10f;
// A braced long gun's stance: the chest turned this far (rad) to the gun's
// side of the target (bladed), and how far the other shoulder may roll
// forward (rad, about the collarbone's root) for that hand to reach.
constexpr float kBlade = 0.7f, kShoulderRoll = 0.45f;
// How far round to its own shoulder's side a braced long gun can point (rad,
// from his riding chest's front; past it he changes shoulders).
constexpr float kLongGunOwnSide = 0.44f;

// How far in front of his shoulder joint a long gun's grip sits aiming, so
// its stock's butt rests in front of the shoulder (photos 2026-10-10: at
// 0.14 m the stock came out through the back of his shoulder).
float StockReach(int type) {
    switch (type) {
    // Its stock is long (at 0.26 and 0.32 it showed through his back, so it
    // was 0.40), but 0.40 held the arm almost straight and its elbow flicked
    // 37-65 deg as the gun changed shoulders (test 2026-10-11): now the clip
    // plane (DrawHeldGun) hides what's behind the shoulder, held as the rest.
    case WEAPONTYPE_SHOTGUN: return 0.26f;
    case WEAPONTYPE_SNIPERRIFLE: case WEAPONTYPE_COUNTRYRIFLE: return 0.32f;
    case WEAPONTYPE_FTHROWER: return 0.18f;
    default: return 0.22f; // M4, AK-47, combat shotgun
    }
}

// Which way each arm's elbow pointed last frame (round its shoulder-hand
// line; 0 right, 1 left), so SolveLimb can't swing it more than
// kElbowStep a frame (StoreElbows keeps it). The elbow's swing is free in a
// two-bone solve: limiting it moves no hand. Test "Elbow jump" 2026-10-11:
// elbows flicked 20-74 deg in a frame where the target line passed near the
// pole (gun hand close to the shoulder, hand-overs).
CVector g_elbowWay[2];
bool g_haveElbowWay[2] = {};
CVector g_drawnHand[2]; // each wrist as last drawn (test photos' aim=24/34)
float g_stockCut = 0.04f; // DrawHeldGun's cut, this far (m) along the barrel from the shoulder joint, not braced (tests: SK_STOCK_CUT)
float g_helperTurn = 0.5f; // how far the shoulder's skin helper turns with a solved upper arm (test env SK_AIM_HELPER)
float g_chestSplit = 0.55f; // the aiming chest turn's share at the upper spine (the rest at the neck; test env SK_AIM_SPLIT)
constexpr float kElbowStep = 6.f * kPi / 180.f;

// A two-bone limb (chain: upper, lower, end, then what rides on the end)
// solved so the end is at `target`, its elbow bent toward `pole`; `helper`
// (the shoulder's skin helper) turns half as far as the upper bone. `arm` (0
// right, 1 left) keeps its elbow from swinging faster than kElbowStep, less
// so as `weight` (how much the solve holds the arm, 0..1) falls: the elbow
// catches up with the riding pose's before the solve lets go (test
// 2026-10-11: held back to the end, it snapped 82 deg in the frame the
// pistol arm finished lowering).
void SolveLimb(RwMatrix* m, const int* chain, int count, int helper, const CVector& target, const CVector& pole, int arm = -1, float weight = 1.f) {
    auto at = [&](int i) { return CVector(m[i].pos.x, m[i].pos.y, m[i].pos.z); };
    CVector S = at(chain[0]), E = at(chain[1]), H = at(chain[2]);
    float a = (E - S).Magnitude(), b = (H - E).Magnitude();
    if (a < 1e-3f || b < 1e-3f) return;
    CVector toward = target - S;
    float dist = std::fmin(std::fmax(toward.Magnitude(), std::fabs(a - b) + 0.01f), (a + b) * 0.999f);
    CVector n = Normalised(toward, Normalised(H - S, CVector(0.f, 0.f, -1.f)));
    CVector p = pole - n * Dot(pole, n);
    p = Normalised(p, Normalised(E - S - n * Dot(E - S, n), CVector(0.f, 0.f, -1.f)));
    if (arm >= 0 && arm < 2 && g_haveElbowWay[arm]) {
        CVector prev = g_elbowWay[arm] - n * Dot(g_elbowWay[arm], n);
        if (prev.Magnitude() > 1e-3f) {
            prev = Normalised(prev, p);
            float angle = std::acos(std::fmin(1.f, std::fmax(-1.f, Dot(prev, p))));
            float loose = 1.f - std::fmin(1.f, std::fmax(0.f, weight));
            float step = kElbowStep + loose * kPi / 12.f; // up to 21 deg a frame (loose squared left 20-35 deg swings in the last 3 frames)
            if (angle > step) {
                CVector axis = Normalised(Cross(prev, p), n);
                p = Normalised(TurnAbout(prev, axis, std::cos(step), std::sin(step)), p);
            }
        }
    }
    float c = std::fmin(std::fmax((a * a + dist * dist - b * b) / (2.f * a * dist), -1.f), 1.f);
    CVector elbow = S + n * (c * a) + p * (std::sqrt(1.f - c * c) * a);
    CVector from = Normalised(E - S, n), to = Normalised(elbow - S, n);
    TurnBones(m, chain, count, S, from, to, 1.f);
    if (helper >= 0) TurnBones(m, &helper, 1, S, from, to, g_helperTurn);
    TurnBones(m, chain + 1, count - 1, at(chain[1]), Normalised(at(chain[2]) - at(chain[1]), n), Normalised(S + n * dist - at(chain[1]), n), 1.f);
}

// Turns a hand (and its fingers) so its `axis` lies along `dir`, and its
// `topAxis` as near `top` as it can, by `weight`.
void AlignHand(RwMatrix* m, const int* grip, int count, int axis, int topAxis, const CVector& dir, const CVector& top, float weight) {
    if (weight <= 0.f) return;
    CVector H(m[grip[0]].pos.x, m[grip[0]].pos.y, m[grip[0]].pos.z);
    TurnBones(m, grip, count, H, Normalised(BoneAxis(m[grip[0]], axis), dir), dir, weight);
    CVector have = BoneAxis(m[grip[0]], topAxis), want = Normalised(top - dir * Dot(top, dir), have);
    have = Normalised(have - dir * Dot(have, dir), want);
    TurnBones(m, grip, count, H, have, want, weight);
}

// GTA's own animations read straight from their loaded keyframes, as GTA's
// blending reads them: a bone's turn relative to its parent bone at a time.
// The Desert Eagle's kick is GTA's fire animation's (user 2026-10-11: "the
// recoil ... should be taken from base game SA"), put on the aimed arm as
// each joint's turn since the moment GTA's animation fires.
struct Quat {
    float x = 0.f, y = 0.f, z = 0.f, w = 1.f;
};

// A loaded animation of one of GTA's anim groups (nullptr while its block
// isn't in memory: GTA streams a weapon's block in while he holds it).
// (plugin-sdk's ms_aAnimAssocGroups is the address of GTA's pointer to the
// groups, 0xB4EA34, not the groups: read through it.)
const CAnimBlendHierarchy* GtaAnimation(int group, int id) {
    auto* groups = *reinterpret_cast<CAnimBlendAssocGroup**>(0xB4EA34);
    if (group < 0 || group >= 118 || !groups) return nullptr;
    const CAnimBlendAssocGroup& g = groups[group];
    if (!g.m_pAnimBlock || !g.m_pAnimBlock->bLoaded || !g.m_pAssociations) return nullptr;
    CAnimBlendStaticAssociation* s = CAnimManager::GetAnimAssociation(group, id);
    const CAnimBlendHierarchy* hier = s ? s->m_pHeirarchy : nullptr;
    return hier && hier->m_pSequences && hier->m_nSeqCount ? hier : nullptr;
}

// One bone's (by SA bone tag) turn in an animation at time t (s): its key
// frames (compressed: 1/4096 quaternions and 1/60 s, or floats; times kept
// as the step from the frame before) blended as GTA does.
bool AnimBoneTurn(const CAnimBlendHierarchy* hier, int bone, float t, Quat& out) {
    for (int s = 0; s < hier->m_nSeqCount; s++) {
        const CAnimBlendSequence& seq = hier->m_pSequences[s];
        if (!(seq.m_nFlags & 0x10) || (seq.m_nHash & 0xFFFFu) != static_cast<unsigned>(bone)) continue; // named by bone tag
        if (!(seq.m_nFlags & 1) || !seq.m_pFrames || !seq.m_nFrameCount) return false;
        bool packed = (seq.m_nFlags & 4) != 0, moves = (seq.m_nFlags & 2) != 0;
        size_t stride = packed ? (moves ? 16 : 10) : (moves ? 32 : 20);
        auto key = [&](int k, Quat& q) {
            const unsigned char* p = static_cast<const unsigned char*>(seq.m_pFrames) + stride * k;
            if (packed) {
                int16_t v[5];
                memcpy(v, p, sizeof v);
                q = {v[0] / 4096.f, v[1] / 4096.f, v[2] / 4096.f, v[3] / 4096.f};
                return v[4] / 60.f;
            }
            float v[5];
            memcpy(v, p, sizeof v);
            q = {v[0], v[1], v[2], v[3]};
            return v[4];
        };
        // Times are steps from the frame before once GTA has unpacked the
        // animation (CalcTotalTime), but a packed one kept in memory has
        // them as times from its start (test 2026-10-11: read as steps, the
        // Desert Eagle's kick came stretched out, late and small): whichever
        // ends at the animation's length.
        // (A packed one's length reads 0: test log "Recoil: animation"; its
        // times 0, 0.233, 0.267... rise frame after frame, steps don't.)
        Quat a, b;
        float sum = 0.f, last = 0.f, before = -1.f;
        bool rising = seq.m_nFrameCount >= 3;
        for (int k = 0; k < seq.m_nFrameCount; k++) {
            last = key(k, b), sum += last;
            if (k >= 2 && last <= before) rising = false;
            before = last;
        }
        bool absolute = hier->m_fTotalTime > 0.f ? std::fabs(sum - hier->m_fTotalTime) > 0.02f && std::fabs(last - hier->m_fTotalTime) <= 0.02f : rising;
        float time = key(0, a);
        if (t <= time) {
            out = a;
            return true;
        }
        for (int k = 1; k < seq.m_nFrameCount; k++) {
            float dt = key(k, b);
            if (absolute) dt -= time;
            if (dt > 0.f && t <= time + dt) {
                float f = (t - time) / dt, sign = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0.f ? -1.f : 1.f;
                Quat q{a.x + (b.x * sign - a.x) * f, a.y + (b.y * sign - a.y) * f, a.z + (b.z * sign - a.z) * f, a.w + (b.w * sign - a.w) * f};
                float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
                if (n < 1e-6f) return false;
                out = {q.x / n, q.y / n, q.z / n, q.w / n};
                return true;
            }
            time += dt;
            a = b;
        }
        out = a;
        return true;
    }
    return false;
}

// A 3x3 rotation by its columns (a bone's right, up, at).
struct M3 {
    CVector c[3];
    CVector operator*(const CVector& v) const { return c[0] * v.x + c[1] * v.y + c[2] * v.z; }
    M3 operator*(const M3& b) const { return {{*this * b.c[0], *this * b.c[1], *this * b.c[2]}}; }
    M3 T() const {
        return {{CVector(c[0].x, c[1].x, c[2].x), CVector(c[0].y, c[1].y, c[2].y), CVector(c[0].z, c[1].z, c[2].z)}};
    }
    static M3 Of(const RwMatrix& m) {
        return {{CVector(m.right.x, m.right.y, m.right.z), CVector(m.up.x, m.up.y, m.up.z), CVector(m.at.x, m.at.y, m.at.z)}};
    }
};

bool g_recoilConj = false; // tests (SK_RECOIL_CONJ 1): GTA's key frame quaternions read the other way round

// As GTA's CQuaternion::Get.
M3 QuatMatrix(Quat q) {
    if (g_recoilConj) q.x = -q.x, q.y = -q.y, q.z = -q.z;
    float x2 = q.x * 2.f, y2 = q.y * 2.f, z2 = q.z * 2.f;
    return {{CVector(1.f - (q.z * z2 + q.y * y2), q.w * z2 + q.x * y2, q.x * z2 - q.w * y2),
             CVector(q.x * y2 - q.w * z2, 1.f - (q.z * z2 + q.x * x2), q.w * x2 + q.y * z2),
             CVector(q.w * y2 + q.x * z2, q.y * z2 - q.w * x2, 1.f - (q.y * y2 + q.x * x2))}};
}

// How far a rotation turns (rad), and about what.
float AxisAngle(const M3& r, CVector& axis) {
    float angle = std::acos(std::fmin(1.f, std::fmax(-1.f, (r.c[0].x + r.c[1].y + r.c[2].z - 1.f) * 0.5f)));
    CVector v(r.c[1].z - r.c[2].y, r.c[2].x - r.c[0].z, r.c[0].y - r.c[1].x);
    if (v.Magnitude() < 1e-6f) {
        axis = CVector(1.f, 0.f, 0.f);
        return 0.f;
    }
    axis = v * (1.f / v.Magnitude());
    return angle;
}

// A right-arm joint turn (in the bone's own frame) as the same turn of the
// left arm's bone, mirrored across his chest by the two bones' bind poses
// (as ApplyGtaArms mirrors whole poses): F = Ar^T S Al, D' = F^T D F.
M3 MirrorTurn(const M3& d, int k) {
    CVector lat = Normalised(g_bindArm[0][1][3] - g_bindArm[1][1][3], CVector(0.f, -1.f, 0.f));
    auto reflect = [&](const CVector& v) { return v - lat * (2.f * Dot(v, lat)); };
    M3 ar{{g_bindArm[0][k][0], g_bindArm[0][k][1], g_bindArm[0][k][2]}};
    M3 sal{{reflect(g_bindArm[1][k][0]), reflect(g_bindArm[1][k][1]), reflect(g_bindArm[1][k][2])}};
    M3 f = ar.T() * sal;
    return f.T() * (d * f);
}

// GTA's fire animation's kick on the gun arm (upper arm, forearm, hand): each
// joint turned as GTA's animation turns it from the start of its fire loop,
// from the moment it fires to the loop's end (fading out over the last 20%,
// where GTA's loop comes back round). In the left hand, mirrored.
void ApplyRecoil(RwMatrix* m, const int* arm, int helper, bool left, float weight) {
    const Aim& a = g_aim;
    if (weight <= 0.f || !a.recoilFrom || !RecoilAnimated(a.weapon) || a.recoilEnd <= a.recoilFire) return;
    float since = static_cast<float>(CTimer::m_snTimeInMilliseconds - a.recoilFrom) / 1000.f, t = a.recoilFire + since;
    if (since < 0.f || t >= a.recoilEnd) return;
    const CAnimBlendHierarchy* hier = GtaAnimation(a.recoilGroup, 224); // every weapon group's fire (PYTHON_PYTHON_FIRE...)
    if (!hier) return;
    float u = (t - a.recoilFire) / (a.recoilEnd - a.recoilFire), f = u < 0.8f ? 0.f : (u - 0.8f) / 0.2f;
    weight *= 1.f - f * f * (3.f - 2.f * f);
    CVector barrelBefore = BoneAxis(m[arm[2]], g_gunAxis);
    static const int kTags[3] = {22, 23, 24}; // right upper arm, forearm, hand
    static const CAnimBlendHierarchy* described = nullptr;
    if (a.traceArms && described != hier) { // tests: how the animation's key frames are kept just now
        described = hier;
        for (int s = 0; s < hier->m_nSeqCount; s++) {
            const CAnimBlendSequence& seq = hier->m_pSequences[s];
            if (!(seq.m_nFlags & 0x10) || (seq.m_nHash & 0xFFFFu) != 22u || !seq.m_pFrames) continue;
            bool packed = (seq.m_nFlags & 4) != 0, moves = (seq.m_nFlags & 2) != 0;
            size_t stride = packed ? (moves ? 16 : 10) : (moves ? 32 : 20);
            std::string times;
            char cell[24];
            for (int k = 0; k < seq.m_nFrameCount && k < 40; k++) {
                const unsigned char* p = static_cast<const unsigned char*>(seq.m_pFrames) + stride * k;
                float v;
                if (packed) { int16_t i[5]; memcpy(i, p, sizeof i); v = i[4] / 60.f; } else { float f[5]; memcpy(f, p, sizeof f); v = f[4]; }
                snprintf(cell, sizeof cell, " %.3f", v);
                times += cell;
            }
            Log("Recoil: animation (group %d) %.3f s long, %s; bone 22: flags %04X, %u frames, times:%s", a.recoilGroup, hier->m_fTotalTime,
                hier->m_bRunningCompressed ? "kept packed" : "unpacked", seq.m_nFlags, seq.m_nFrameCount, times.c_str());
        }
    }
    float turned[3] = {};
    for (int j = 0; j < 3; j++) {
        Quat q0, q1;
        if (!AnimBoneTurn(hier, kTags[j], a.recoilStart, q0) || !AnimBoneTurn(hier, kTags[j], t, q1)) continue;
        M3 d = QuatMatrix(q0).T() * QuatMatrix(q1); // the joint's turn since the loop's start, in its own frame
        if (left) d = MirrorTurn(d, j + 1);
        M3 b = M3::Of(m[arm[j]]);
        CVector axis;
        float angle = AxisAngle(b * (d * b.T()), axis) * weight;
        int count = 1;
        while (j + count < 5 && arm[j + count] >= 0) count++;
        CVector pivot(m[arm[j]].pos.x, m[arm[j]].pos.y, m[arm[j]].pos.z);
        TurnBonesAbout(m, arm + j, count, pivot, axis, angle);
        if (j == 0 && helper >= 0) TurnBonesAbout(m, &helper, 1, pivot, axis, angle * g_helperTurn);
        turned[j] = angle;
    }
    if (a.traceArms) { // tests: the kick, frame by frame (the barrel should rise)
        CVector after = BoneAxis(m[arm[2]], g_gunAxis);
        float rise = (std::asin(std::fmin(1.f, std::fmax(-1.f, after.z))) - std::asin(std::fmin(1.f, std::fmax(-1.f, barrelBefore.z)))) * 180.f / kPi;
        Log("Recoil: +%.3f s (anim %.3f of %.3f), upper arm %.1f, forearm %.1f, hand %.1f deg; barrel rose %.1f deg (%s hand)", since, t, a.recoilEnd,
            turned[0] * 180.f / kPi, turned[1] * 180.f / kPi, turned[2] * 180.f / kPi, rise, left ? "left" : "right");
    }
}

// The gun model's own muzzle: where its flash part ("gunflash", which GTA
// lights at each shot) sits, in the gun's (right hand's) frame. False if the
// model has none.
// `along`: the way it faces along the barrel, its frame's x (GTA spins the
// flash about that axis at each shot, DoGunFlash).
bool FlashOf(CPed* ped, int weapon, CVector& out, CVector* along) {
    static int model = -1;
    static CVector at, x;
    if (model != weapon) {
        auto* clump = ped ? reinterpret_cast<RpClump*>(ped->m_pWeaponObject) : nullptr;
        RwFrame* f = ped ? ped->m_pGunflashObject : nullptr;
        CWeaponInfo* wi = CWeaponInfo::GetWeaponInfo(static_cast<eWeaponType>(weapon), 1);
        if (!clump || !f || !wi || ped->m_nWeaponModelId != wi->m_nModelId) return false; // the gun in his hand is that one
        RwFrame* root = RpClumpGetFrame(clump);
        CVector p(0.f, 0.f, 0.f), d(1.f, 0.f, 0.f);
        for (; f && f != root; f = RwFrameGetParent(f)) {
            const RwMatrix* mm = RwFrameGetMatrix(f);
            CVector r(mm->right.x, mm->right.y, mm->right.z), u(mm->up.x, mm->up.y, mm->up.z), a(mm->at.x, mm->at.y, mm->at.z);
            p = CVector(mm->pos.x, mm->pos.y, mm->pos.z) + r * p.x + u * p.y + a * p.z;
            d = r * d.x + u * d.y + a * d.z;
        }
        if (f != root) return false;
        // Some models' flash faces back down the barrel (the pump shotgun's,
        // the AK's: test 2026-10-11, x -0.98): the axis, forward.
        model = weapon, at = p, x = Normalised(d.x < 0.f ? d * -1.f : d, CVector(1.f, 0.f, 0.f));
    }
    out = at;
    if (along) *along = x;
    return true;
}

// SA's hands have their four fingers as one, in two joints (bones 25-26
// right, 35-36 left; the thumb is skinned to the hand). Skate's pose leaves
// them straight, so a hand on a gun lay open (photos 2026-10-11: the front
// hand under the shotguns' forend like a tray). Curls them in toward the
// palm (the hand's +y): `base` radians at the knuckles, `tip` more at the
// middle joints, by `weight`. arm = upper, lower, hand, finger, finger 2.
void CurlFingers(RwMatrix* m, const int* arm, float base, float tip, float weight) {
    if (weight <= 0.f || arm[3] < 0) return;
    CVector along = BoneAxis(m[arm[2]], 0), palm = BoneAxis(m[arm[2]], 1);
    CVector axis = Normalised(Cross(along, palm), BoneAxis(m[arm[2]], 2)); // turning +x toward the palm
    TurnBonesAbout(m, arm + 3, 2, CVector(m[arm[3]].pos.x, m[arm[3]].pos.y, m[arm[3]].pos.z), axis, base * weight);
    if (arm[4] >= 0) TurnBonesAbout(m, arm + 4, 1, CVector(m[arm[4]].pos.x, m[arm[4]].pos.y, m[arm[4]].pos.z), axis, tip * weight);
}

// How far each hand's fingers curl holding a gun (radians at the knuckles,
// then the middle joints): the grip hand closed round the grip, the front
// hand round the forend (test env SK_CURL_GRIP / SK_CURL_FORE "base,tip" deg).
float g_curlGrip[2] = {1.2f, 1.1f}, g_curlFore[2] = {0.9f, 0.8f};

// CJ's upper body with a gun on the board, over Skate's riding pose (user
// 2026-10-10: "catching the skate animation in the arms" while he aims;
// the off hand on a two-handed gun, even through tricks). Aiming: his
// chest turns part of the way to the target (between the riding stance
// and GTA's square-on aim), his head looks along the gun, his arms are
// solved to hold the gun on it, their elbows partly where the riding pose
// puts them. Two-handed guns: the right hand at the shoulder, the left on
// the foregrip; not aiming, both hands keep the gun at a low ready that
// rides with his body through ollies and flips. Everything eases in and out.
void AimBody(RpHAnimHierarchy* h, RwMatrix* m) {
    auto id = [&](int boneId) { return RpHAnimIDGetIndex(h, boneId); };
    auto at = [&](int i) { return CVector(m[i].pos.x, m[i].pos.y, m[i].pos.z); };
    int spine1 = id(3), neck = id(4), head = id(5);
    int right[5] = {id(22), id(23), id(24), id(25), id(26)}, left[5] = {id(32), id(33), id(34), id(35), id(36)};
    if (spine1 < 0 || neck < 0 || head < 0 || right[2] < 0 || left[2] < 0) return;
    auto ease = [](float t) { return t * t * (3.f - 2.f * t); };
    g_aim.foreMiss = 0.f;
    float w = g_aim.havePoint ? ease(g_aim.arm) : 0.f;           // aiming
    if (w <= 0.f) g_aim.chestTurn = 0.f;
    bool two = TwoHanded(g_aim.weapon);
    float wc = two ? ease(g_aim.carry) * (1.f - w) : 0.f;       // low ready, two-handed
    bool leftGun = g_aim.gunHand == 1;                          // a pistol in his left hand, a long gun on his left shoulder
    float p = g_aim.swap, meet = p <= 0.f ? 0.f : p < 0.5f ? ease(p * 2.f) : ease((1.f - p) * 2.f); // the hand-over
    {   // The riding chest, before it turns: UpdateAim judges the target's side from it.
        CVector sr = at(right[0]), sl = at(left[0]);
        g_aim.chestPos = (sr + sl) * 0.5f;
        g_aim.chestRight = Normalised(sr - sl, CVector(1.f, 0.f, 0.f));
        g_aim.haveChest = true;
    }
    if (w > 0.f || wc > 0.f || meet > 0.f) {
        const CVector worldUp(0.f, 0.f, 1.f);
        auto frame = [&](CVector& c, CVector& r, CVector& u, CVector& f) {
            CVector sr = at(right[0]), sl = at(left[0]);
            c = (sr + sl) * 0.5f;
            r = Normalised(sr - sl, CVector(1.f, 0.f, 0.f));
            u = Normalised(at(neck) - at(spine1), worldUp);
            f = Normalised(Cross(u, r), CVector(0.f, 1.f, 0.f));
        };
        CVector chest, chestRight, chestUp, chestFwd;
        frame(chest, chestRight, chestUp, chestFwd);
        const CVector& point = g_aim.armPoint;
        if (w > 0.f) {
            // The chest turns part way round to the target, leans a little
            // with its height, split between the spine and the chest. A long
            // gun lies across it from the far shoulder, a bladed stance: less
            // turn brings the near (foregrip) shoulder forward (at 0.65 that
            // hand fell short and the pump shotgun's stock went out his back).
            CVector to = Normalised(point - chest, chestFwd);
            float yaw = AngleAbout(chestFwd, to, worldUp);
            // Round behind him it counts on the gun's side: no whipping round
            // as a target crosses straight behind (it changes hands past it).
            float work = WorkSide(g_aim.weapon, g_aim.gunHand);
            if (g_aim.twin) {
                // Akimbo: both hands aim, so it turns the short way round. (Counted
                // round the right gun's side, a target behind-left turned his chest
                // right, away from it: user 2026-10-12, Tec-9s after a revert.)
                // Near straight behind it keeps the way it's turning.
                if (std::fabs(yaw) > kTwinKeepTurn && g_aim.chestTurn * yaw < 0.f && std::fabs(g_aim.chestTurn) > 0.2f) yaw -= 2.f * kPi * (yaw > 0.f ? 1.f : -1.f);
            } else if (yaw * work < -AcrossMost(g_aim.weapon)) {
                yaw += 2.f * kPi * work;
            }
            // Changing hands he squares up (the gun comes round in front of
            // him), and the turn never jumps: it moves at most kChestTurnRate
            // (test "Elbow jump" 2026-10-11: at a hand-over with the target
            // behind him the gun's side flipped and so did his chest, +60 to
            // -60 deg in a frame, both elbows 58-60 deg).
            // A long gun braced in one shoulder: the chest faces kBlade to that
            // side of the target, so the other shoulder is forward and that
            // hand reaches the foregrip (test 2026-10-11: at 45% of the turn,
            // with the stock in the shoulder, it fell up to 30 cm short).
            // (The minigun: MinigunAim twists his upper body the rest of the way.)
            float turnTo = two ? yaw + (g_aim.gunHand == 1 ? kBlade : -kBlade) : yaw * 0.5f;
            float want = std::fmin(std::fmax(turnTo, -1.05f), 1.05f) * w * (1.f - meet);
            float step = kChestTurnRate * CTimer::ms_fTimeStep / 50.f;
            g_aim.chestTurn += std::fmin(std::fmax(want - g_aim.chestTurn, -step), step);
            float turn = g_aim.chestTurn;
            float lean = std::fmin(std::fmax(std::asin(std::fmin(std::fmax(to.z, -1.f), 1.f)) * 0.35f, -0.35f), 0.35f) * w;
            int upper[19] = {neck, head, id(6), id(7), id(8), id(31), left[0], left[1], left[2], left[3], left[4],
                             id(21), right[0], right[1], right[2], right[3], right[4], id(301), id(302)};
            int chestSet[20];
            chestSet[0] = spine1;
            std::copy(upper, upper + 19, chestSet + 1);
            TurnBonesAbout(m, chestSet, 20, at(spine1), worldUp, turn * g_chestSplit);
            TurnBonesAbout(m, upper, 19, at(neck), worldUp, turn * (1.f - g_chestSplit));
            frame(chest, chestRight, chestUp, chestFwd);
            TurnBonesAbout(m, chestSet, 20, at(spine1), chestRight, -lean);
            frame(chest, chestRight, chestUp, chestFwd);
            // The head looks along the gun with what's left.
            int headSet[4] = {head, id(6), id(7), id(8)};
            CVector look = Normalised(point - at(head), chestFwd);
            float headYaw = std::fmin(std::fmax(AngleAbout(chestFwd, look, chestUp), -1.f), 1.f) * 0.6f * w;
            TurnBonesAbout(m, headSet, 4, at(head), chestUp, headYaw);
            float headPitch = std::fmin(std::fmax(std::asin(std::fmin(std::fmax(Dot(look, chestUp), -1.f), 1.f)), -0.5f), 0.5f) * 0.5f * w;
            TurnBonesAbout(m, headSet, 4, at(head), chestRight, -headPitch);
        }
        if (two) {
            // The grip hand. Not aiming: the low ready (a little of the
            // riding motion stays). Aiming, as GTA holds a rifle or shotgun:
            // the stock in the shoulder pocket, the grip close in under it,
            // the elbow raised out to the side, the wrist bent so the barrel
            // runs at the target (user 2026-10-10: held "like a pistol").
            // On the right shoulder, or the same mirrored on the left when
            // the target goes over to his left (UpdateAim; user 2026-10-10:
            // pass it off automatically, every gun): the left hand on the
            // grip (GTA's gun drawn on it, DrawHeldGun), the right on
            // the foregrip. Changing shoulders, the gun comes down to his
            // chest's middle, both hands on the grip, changes hands halfway
            // and goes up to the other shoulder.
            const int* gunArm = leftGun ? left : right;
            const int* freeArm = leftGun ? right : left;
            int gunHelper = leftGun ? id(302) : id(301), freeHelper = leftGun ? id(301) : id(302);
            CVector side = chestRight * (leftGun ? -1.f : 1.f); // toward the gun's shoulder
            int topAxis = leftGun ? MirrorAxis(g_gunUp) : g_gunUp, otherTop = leftGun ? g_gunUp : MirrorAxis(g_gunUp);
            CVector shoulder = at(gunArm[0]), animHand = at(gunArm[2]);
            CVector aimDir = Normalised(point - shoulder, chestFwd);
            CVector aimHand = shoulder + aimDir * StockReach(g_aim.weapon) - side * 0.09f - chestUp * 0.04f;
            // Aiming, the butt goes in the pocket of the grip hand's own
            // shoulder (user 2026-10-11: across his chest it ended at his
            // breastbone, "the gun stock should be in your right shoulder"):
            // the grip a stock's length (the model's) in front of it. Exact
            // after the arm is solved (the butt is measured and the arm moved).
            CVector pocket = shoulder + chestFwd * kPocketFwd - side * kPocketIn - worldUp * kPocketDown;
            CVector butt;
            int buttKind = ButtOf(g_aim.weapon, butt);
            if (buttKind) aimHand = pocket + aimDir * ((buttKind == 1 ? kStocklessGap : 0.f) - butt.x) - worldUp * butt.z;
            CVector readyDir = Normalised(chestFwd * 0.85f - chestUp * 0.45f - side * 0.3f, chestFwd);
            CVector readyHand = shoulder - chestUp * 0.3f + chestFwd * 0.22f - side * 0.02f;
            CVector meetAt = chest + chestFwd * 0.36f - chestUp * 0.14f, meetDir = Normalised(chestFwd * 0.85f - chestUp * 0.5f, chestFwd);
            float holdReady = wc * 0.85f;
            CVector target = animHand + (readyHand - animHand) * holdReady + (aimHand - animHand) * w;
            target = target + (meetAt + side * 0.03f - target) * meet;
            // The other hand has to reach the foregrip with its elbow a little
            // bent: where it couldn't, the gun comes in toward that shoulder
            // (arm trace 2026-10-10: at the low ready it fell 16-25 cm short;
            // aiming the shotgun its arm was locked straight).
            float wl = std::fmax(std::fmax(w, ease(g_aim.carry)), meet);
            float reach = ForegripReach(g_aim.weapon);
            // The shotguns: the pump / forend where the model has it (PumpOf),
            // the pump shotgun's sliding back and forward after each shot.
            CVector pump;
            bool havePump = PumpOf(g_aim.weapon, pump);
            if (!havePump && g_gunShape.model == g_aim.weapon && !g_gunShape.points.empty()) { // other long guns: their underside at the foregrip
                float y, z;
                if (GunUnderside(g_gunShape.points, reach, y, z)) pump = CVector(reach, y, z), havePump = true;
            }
            float stroke = 0.f;
            if (havePump) {
                if (g_aim.weapon == WEAPONTYPE_SHOTGUN) {
                    float t = static_cast<float>(GetTickCount64() - g_aim.lastShotAt) / 1000.f;
                    if (t > 0.12f && t < 0.6f) {
                        // Back and forward along the gun, on its underside
                        // all the way (GTA's model has no moving pump: the
                        // hand slides, as in GTA's own shotgun animation).
                        stroke = kPumpStroke * std::sin(kPi * (t - 0.12f) / 0.48f);
                        float y, z;
                        if (GunUnderside(g_gunShape.points, pump.x - stroke, y, z)) pump = CVector(pump.x - stroke, y, z);
                    }
                }
                reach = pump.Magnitude();
            }
            {
                CVector dir = Normalised(readyDir * holdReady + Normalised(point - target, aimDir) * w, aimDir);
                CVector toFree = at(freeArm[0]) - (target + dir * reach);
                float freeLen = (at(freeArm[1]) - at(freeArm[0])).Magnitude() + (at(freeArm[2]) - at(freeArm[1])).Magnitude();
                float over = toFree.Magnitude() - freeLen * 0.95f;
                g_aim.dbgPull = over > 0.f ? over * wl * (1.f - meet) : 0.f;
                if (over > 0.f) target = target + Normalised(toFree, side * -1.f) * (over * wl * (1.f - meet));
                // Never into his shoulder: the grip stays 20 cm out (test
                // 2026-10-11: pulled to 12 cm, the gun arm folded shut and its
                // elbow flicked 28-50 deg).
                CVector out = target - shoulder;
                if (out.Magnitude() < 0.2f) target = shoulder + Normalised(out, aimDir) * 0.2f;
            }
            g_aim.dbgReach = (target - shoulder).Magnitude();
            CVector restPole = Normalised(side * (0.5f + 0.4f * w) - chestUp * (0.8f - 0.95f * w), side);
            // Changing shoulders, both elbows ease to the same neutral way
            // (down, a little out on their own side) as the hands meet, so
            // the arms' roles swap with nothing to jump (test "Elbow jump"
            // 2026-10-11: at every long gun's change both elbows flipped 70-74
            // deg in a frame: the gun arm's elbow was out and up, the other's down).
            // Neutral: out to its own side, a little down and back (holding a
            // gun before the chest, elbows go out; straight down lay along the
            // arm and flicked 20-57 deg as the hands came in).
            restPole = Normalised(restPole * (1.f - meet) + Normalised(side * 0.7f - chestUp * 0.5f - chestFwd * 0.2f, side) * meet, side);
            float own = std::fmin(1.f, holdReady * 0.7f + w * 0.85f + meet);
            CVector pole = Normalised(at(gunArm[1]) - shoulder, restPole) * (1.f - own) + restPole * own;
            float gunWeight = std::fmin(1.f, w + holdReady + meet);
            SolveLimb(m, gunArm, 5, gunHelper, target, pole, leftGun ? 1 : 0, gunWeight);
            CVector gunDir;
            auto alignGun = [&] {
                gunDir = Normalised(readyDir * holdReady + Normalised(point - at(gunArm[2]), aimDir) * w, aimDir);
                gunDir = Normalised(gunDir + (meetDir - gunDir) * meet, meetDir);
                // The barrel itself along gunDir (BoreOf: the models sit tilted in
                // the hand); in the left hand the gun is turned half round its x.
                CVector bore;
                if (BoreOf(g_aim.weapon, bore)) {
                    if (leftGun) bore = CVector(bore.x, -bore.y, -bore.z);
                    AlignHandAlong(m, gunArm + 2, 3, bore, topAxis, gunDir, worldUp, gunWeight);
                } else {
                    AlignHand(m, gunArm + 2, 3, g_gunAxis, topAxis, gunDir, worldUp, gunWeight);
                }
            };
            alignGun();
            // The butt into the shoulder pocket: where it came out, the wrist
            // moves by the miss and the arm is solved again (turning the hand
            // about the wrist leaves the miss as it was, so one pass does it).
            float brace = w * (1.f - meet);
            g_aim.buttMiss = 0.f;
            if (buttKind && brace > 0.f) {
                CVector rear = pocket + (buttKind == 1 ? gunDir * kStocklessGap : CVector(0.f, 0.f, 0.f));
                CVector shift = (rear - GunToWorld(m[gunArm[2]], leftGun, butt)) * brace;
                if (shift.Magnitude() > 0.002f) {
                    CVector wrist = at(gunArm[2]) + shift, out = wrist - shoulder;
                    if (out.Magnitude() < 0.2f) wrist = shoulder + Normalised(out, aimDir) * 0.2f;
                    SolveLimb(m, gunArm, 5, gunHelper, wrist, pole, leftGun ? 1 : 0, gunWeight);
                    alignGun();
                }
                g_aim.buttMiss = (rear - GunToWorld(m[gunArm[2]], leftGun, butt)).Magnitude();
            }
            // Where DrawHeldGun cuts off what's behind: braced, just behind
            // the butt (none of the gun is inside him to hide); otherwise at
            // the front of the shoulder (a low ready, a hand-over).
            {
                CVector b = BoneAxis(m[gunArm[2]], g_gunAxis);
                float cut = g_stockCut + (g_aim.weapon == WEAPONTYPE_SHOTGUN ? 0.04f : 0.f);
                CVector loose = shoulder + b * cut;
                g_aim.cutAt = loose;
                if (buttKind && brace > 0.f) g_aim.cutAt = loose + (GunToWorld(m[gunArm[2]], leftGun, butt) - b * 0.03f - loose) * brace;
                g_aim.cutFrame = CTimer::m_FrameCounter;
            }
            // The other hand on the foregrip, wherever the gun is; on the
            // grip beside the gun hand while it changes hands.
            // The wrist goes just under the foregrip and a little back toward
            // that hand's side, so the palm (+y, turned up) is under the gun.
            CVector barrel, top, palmDir, fingers, grip, freeTarget;
            CVector freeHand = at(freeArm[2]);
            auto placeGrip = [&] {
                barrel = BoneAxis(m[gunArm[2]], g_gunAxis), top = BoneAxis(m[gunArm[2]], topAxis);
                // As a real shooter holds a forend (user 2026-10-11: the flat
                // palm "does not look realistic"): the palm cups its underside
                // from his own side, facing up and in toward the gun's shoulder
                // side; the fingers run across under it, a little forward, and
                // curl up its far side (CurlFingers); the thumb lies along the
                // near side.
                palmDir = Normalised(top * 0.85f + side * 0.5f, top);
                fingers = Normalised(side * 0.8f + barrel * 0.4f, side);
                fingers = Normalised(fingers - palmDir * Dot(fingers, palmDir), side);
                grip = at(gunArm[2]) + barrel * reach + top * 0.03f - fingers * 0.04f;
                // On a gun with a measured underside the palm's middle is against
                // it: the wrist a palm's length back along the fingers, the
                // palm's thickness off it, a little to his side of its middle.
                if (havePump) grip = GunToWorld(m[gunArm[2]], leftGun, pump) - fingers * 0.05f - palmDir * 0.03f - side * 0.01f;
                grip = grip + (meetAt - side * 0.03f - grip) * meet;
                freeTarget = freeHand + (grip - freeHand) * wl;
            };
            placeGrip();
            // Out of that arm's reach, its shoulder rolls forward about the
            // collarbone's root, only as far as it needs (up to
            // kShoulderRoll), as a shooter's support shoulder does.
            g_aim.dbgRoll = 0.f;
            if (int clav = leftGun ? id(21) : id(31); clav >= 0 && wl > 0.f) {
                float len = (at(freeArm[1]) - at(freeArm[0])).Magnitude() + (at(freeArm[2]) - at(freeArm[1])).Magnitude();
                CVector C = at(clav), S = at(freeArm[0]);
                CVector a = Normalised(S - C, side * -1.f), b = Normalised(freeTarget - C, chestFwd);
                float theta = std::acos(std::fmin(1.f, std::fmax(-1.f, Dot(a, b))));
                if (theta > 1e-3f && (freeTarget - S).Magnitude() > len * 0.97f) {
                    CVector axis = Normalised(Cross(a, b), chestUp);
                    auto shoulderAt = [&](float angle) { return C + TurnAbout(S - C, axis, std::cos(angle), std::sin(angle)); };
                    float lo = 0.f, hi = std::fmin(theta, kShoulderRoll);
                    if ((freeTarget - shoulderAt(hi)).Magnitude() <= len * 0.97f) {
                        for (int k = 0; k < 10; k++) {
                            float mid = (lo + hi) * 0.5f;
                            ((freeTarget - shoulderAt(mid)).Magnitude() <= len * 0.97f ? hi : lo) = mid;
                        }
                    }
                    int set[7] = {clav, freeArm[0], freeArm[1], freeArm[2], freeArm[3], freeArm[4], freeHelper};
                    TurnBonesAbout(m, set, 7, C, axis, hi);
                    g_aim.dbgRoll = hi;
                }
                // Still out of reach (the target swung round to the gun's own
                // side faster than his chest turns or the gun changes
                // shoulders): the gun comes off the shoulder toward that hand
                // by what's missing. A hand off the gun looked worse than a
                // butt off the shoulder for a moment (test 2026-10-11: rolling
                // and turning, it fell 3-25 cm short).
                float shortBy = (freeTarget - at(freeArm[0])).Magnitude() - len * 0.97f;
                if (shortBy > 0.003f && brace > 0.f) {
                    CVector toward = Normalised(at(freeArm[0]) - freeTarget, side * -1.f);
                    SolveLimb(m, gunArm, 5, gunHelper, at(gunArm[2]) + toward * (shortBy * brace), pole, leftGun ? 1 : 0, gunWeight);
                    alignGun();
                    placeGrip();
                    g_aim.buttMiss = (pocket - GunToWorld(m[gunArm[2]], leftGun, butt)).Magnitude();
                    if (buttKind) { // the cut follows the butt
                        CVector b2 = BoneAxis(m[gunArm[2]], g_gunAxis);
                        CVector loose = shoulder + b2 * (g_stockCut + (g_aim.weapon == WEAPONTYPE_SHOTGUN ? 0.04f : 0.f));
                        g_aim.cutAt = loose + (GunToWorld(m[gunArm[2]], leftGun, butt) - b2 * 0.03f - loose) * brace;
                    }
                }
            }
            CVector freePole = Normalised(side * -0.4f - chestUp * 0.8f, chestUp * -1.f);
            freePole = Normalised(freePole * (1.f - meet) + Normalised(side * -0.7f - chestUp * 0.5f - chestFwd * 0.2f, side * -1.f) * meet, side * -1.f);
            float freeOwn = 0.7f * wl * (1.f - meet) + meet; // as the gun arm's at the hand-over (full)
            CVector fp = Normalised(at(freeArm[1]) - at(freeArm[0]), freePole) * (1.f - freeOwn) + freePole * freeOwn;
            SolveLimb(m, freeArm, 5, freeHelper, freeTarget, fp, leftGun ? 0 : 1, wl);
            g_aim.foreMiss = wl >= 0.99f ? (at(freeArm[2]) - grip).Magnitude() : 0.f;
            static ULONGLONG pumpShot = 0;
            static float pumpBack = 0.f, pumpMiss = 0.f;
            static bool pumpLogged = true;
            if (g_aim.traceArms && g_aim.weapon == WEAPONTYPE_SHOTGUN && g_aim.lastShotAt) { // tests: every shot's pump
                if (pumpShot != g_aim.lastShotAt) pumpShot = g_aim.lastShotAt, pumpBack = pumpMiss = 0.f, pumpLogged = false;
                pumpBack = std::fmax(pumpBack, stroke);
                pumpMiss = std::fmax(pumpMiss, g_aim.foreMiss);
                if (!pumpLogged && GetTickCount64() - pumpShot > 650) {
                    Log("Pump: after a shot the front hand slid back %.3f m and forward (front hand off the gun max %.3f m)", pumpBack, pumpMiss);
                    pumpLogged = true;
                }
            }
            // Palm up under it: a hand's +y is its palm (as the gun hand's +y
            // faces the grip); turned down, the fingers hung off the gun.
            AlignHand(m, freeArm + 2, 3, 0, 1, fingers, palmDir, wl * (1.f - meet));
            if (meet > 0.f) AlignHand(m, freeArm + 2, 3, g_gunAxis, otherTop, gunDir, worldUp, meet); // taking the grip
            CurlFingers(m, freeArm, g_curlFore[0] + (g_curlGrip[0] - g_curlFore[0]) * meet, g_curlFore[1] + (g_curlGrip[1] - g_curlFore[1]) * meet, wl);
            static int traced = 0;
            if (g_aim.traceArms && ++traced % 20 == 0) { // tests: can each arm reach its target
                auto len = [&](const int* arm) { return (at(arm[1]) - at(arm[0])).Magnitude() + (at(arm[2]) - at(arm[1])).Magnitude(); };
                Log("Arm trace: gun arm %.3f to target of %.3f long, missed by %.3f; other arm %.3f to foregrip of %.3f long, missed by %.3f, "
                    "foregrip %.3f above its shoulder; gun %.0f deg from chest forward; palm axis . top %.2f, fingers . side %.2f; butt %.3f from the shoulder pocket, other shoulder rolled %.0f deg",
                    (target - shoulder).Magnitude(), len(gunArm), (at(gunArm[2]) - target).Magnitude(), (freeTarget - at(freeArm[0])).Magnitude(),
                    len(freeArm), (at(freeArm[2]) - freeTarget).Magnitude(), Dot(grip - at(freeArm[0]), worldUp),
                    AngleAbout(chestFwd, barrel, chestUp) * 180.f / kPi, Dot(BoneAxis(m[freeArm[2]], 1), top), Dot(BoneAxis(m[freeArm[2]], 0), side), g_aim.buttMiss, g_aim.dbgRoll * 180.f / kPi);
            }
        } else {
            // One-handed: the gun arm reaches out at the target, its elbow
            // partly where the riding pose bends it. A pistol aims from the
            // hand on the target's side; changing sides, both hands meet in
            // front of his chest and it changes hands halfway (UpdateAim).
            const int* gunArm = leftGun ? left : right;
            const int* freeArm = leftGun ? right : left;
            int gunHelper = leftGun ? id(302) : id(301), freeHelper = leftGun ? id(301) : id(302);
            float side = leftGun ? -1.f : 1.f; // chestRight, toward the gun's side
            // Akimbo: each arm points no further across his body than kTwinAcross,
            // nor further round behind on its own side than kTwinBack, from his
            // chest as turned (the target turned back to the nearer: TwinArmYaw).
            auto across = [&](const CVector& pt, float armSide) {
                if (!g_aim.twin) return pt;
                static float armAngle[2];
                static int choice[2];
                static unsigned armFrame[2];
                int k = armSide > 0.f ? 0 : 1;
                float y = ChestYaw(pt); // + toward his left
                float want = TwinArmAngle(y, armSide, choice[k]);
                unsigned frameNow = CTimer::m_FrameCounter;
                if (armFrame[k] != frameNow) { // once a frame: moved along its range toward `want`
                    if (armFrame[k] + 1 != frameNow) armAngle[k] = want;
                    float step = kTwinArmRate * CTimer::ms_fTimeStep / 50.f;
                    armAngle[k] += std::fmin(std::fmax(want - armAngle[k], -step), step);
                    armFrame[k] = frameNow;
                }
                float turn = WrapPi(armAngle[k] * armSide + g_aim.chestTurn - y);
                if (std::fabs(turn) < 1e-4f) return pt;
                CVector hz = pt - g_aim.chestPos;
                float dz = hz.z;
                hz.z = 0.f;
                return g_aim.chestPos + TurnAbout(hz, worldUp, std::cos(turn), std::sin(turn)) + CVector(0.f, 0.f, dz);
            };
            const CVector gunPoint = across(point, side);
            CVector shoulder = at(gunArm[0]), animHand = at(gunArm[2]);
            float reachLen = (at(gunArm[1]) - shoulder).Magnitude() + (animHand - at(gunArm[1])).Magnitude();
            CVector aimDir = Normalised(gunPoint - shoulder, chestFwd);
            CVector aimHand = shoulder + aimDir * (reachLen * 0.92f);
            CVector meetAt = chest + chestFwd * 0.32f - chestUp * 0.12f;
            // Round the shoulder, not straight across: going from the hands'
            // meeting point before his chest to a target behind him, a
            // straight line passed by the shoulder and the arm whipped round
            // (test 2026-10-11: elbow 10-15 cm in a frame).
            auto arc = [&](const CVector& a, const CVector& b, float t) {
                CVector ra = a - shoulder, rb = b - shoulder;
                float la = ra.Magnitude(), lb = rb.Magnitude();
                if (la < 1e-3f || lb < 1e-3f) return a + (b - a) * t;
                CVector da = ra * (1.f / la), db = rb * (1.f / lb);
                float angle = std::acos(std::fmin(1.f, std::fmax(-1.f, Dot(da, db))));
                if (angle < 1e-3f) return a + (b - a) * t;
                CVector axis = Cross(da, db);
                axis = axis.Magnitude() > 1e-4f ? axis * (1.f / axis.Magnitude()) : chestUp;
                return shoulder + TurnAbout(da, axis, std::cos(angle * t), std::sin(angle * t)) * (la + (lb - la) * t);
            };
            // Thrown weapons and the detonator aren't pointed: the arm rides
            // (GTA's throw animation throws, ApplyRig); the chest still turns.
            const float wArm = ArmAims(g_aim.weapon) ? w : 0.f;
            CVector target = arc(animHand, aimHand, wArm);
            target = arc(target, meetAt + chestRight * (0.03f * side), meet);
            {   // The hand moves at most kGunHandSpeed from his shoulder (test
                // 2026-10-11: after a hand-over to a target behind him it
                // swung round at 6 m/s, the elbow whipping 15 cm a frame).
                static CVector last[2];
                static unsigned lastFrame[2] = {};
                int k = leftGun ? 1 : 0;
                CVector rel = target - shoulder;
                if (lastFrame[k] + 1 == CTimer::m_FrameCounter) {
                    CVector d = rel - last[k];
                    float most = kGunHandSpeed * CTimer::ms_fTimeStep / 50.f;
                    if (d.Magnitude() > most) rel = last[k] + d * (most / d.Magnitude()), target = shoulder + rel;
                }
                last[k] = rel, lastFrame[k] = CTimer::m_FrameCounter;
            }
            CVector restPole = Normalised(chestRight * (0.5f * side) - chestUp * 0.8f, chestRight * side);
            float held = std::fmin(1.f, wArm + meet);
            float own = held * 0.5f;
            CVector pole = Normalised(at(gunArm[1]) - shoulder, restPole) * (1.f - own) + restPole * own;
            SolveLimb(m, gunArm, 5, gunHelper, target, pole, leftGun ? 1 : 0, held);
            CVector gunDir = Normalised(Normalised(gunPoint - at(gunArm[2]), aimDir) * (1.f - meet) + chestFwd * meet, aimDir);
            // Where the gun's top faces: up, or for a gangster-style pistol in
            // toward his chest (left of the barrel in the right hand, right of
            // it in the left). Changing hands it rolls upright as the hands
            // meet, so it changes hands without turning over.
            // Gangster style is GTA's dual-wield cant (user 2026-10-11: "tilted
            // chamber side up slightly to match in game"): the top kGangsterRoll
            // in from upright (GTA's colt45pro/sawnoffpro hold measured
            // 53-60 deg in the hand, test gta-gangster-pose.txt), not flat.
            CVector topDir = worldUp;
            if (Gangster(g_aim.weapon)) {
                CVector in = Normalised(Cross(worldUp, gunDir), chestRight * -1.f) * side;
                CVector canted = Normalised(in * std::sin(kGangsterRoll) + worldUp * std::cos(kGangsterRoll), worldUp);
                topDir = Normalised(canted * (1.f - meet) + worldUp * meet, worldUp);
            }
            AlignHand(m, gunArm + 2, 3, g_gunAxis, leftGun ? MirrorAxis(g_gunUp) : g_gunUp, gunDir, topDir, held);
            ApplyRecoil(m, gunArm, gunHelper, leftGun, w * (1.f - meet)); // GTA's own kick after a shot (the Desert Eagle)
            if (g_aim.twin) {
                // Akimbo: the other gun, in the other hand, aims too (mirrored
                // hold, the same cant to its own side, its own reach).
                float fs = -side;
                CVector fPoint = across(point, fs);
                CVector fShoulder = at(freeArm[0]), fAnim = at(freeArm[2]);
                float fLen = (at(freeArm[1]) - fShoulder).Magnitude() + (fAnim - at(freeArm[1])).Magnitude();
                CVector fDir = Normalised(fPoint - fShoulder, chestFwd);
                CVector fTarget = fAnim + (fShoulder + fDir * (fLen * 0.92f) - fAnim) * w;
                {   // at most kGunHandSpeed from its shoulder, as the gun arm (test 2026-10-11: when
                    // the locked target fell, this hand snapped 64 cm in a frame)
                    static CVector last;
                    static unsigned lastFrame = 0;
                    CVector rel = fTarget - fShoulder;
                    if (lastFrame + 1 == CTimer::m_FrameCounter) {
                        CVector d = rel - last;
                        float most = kGunHandSpeed * CTimer::ms_fTimeStep / 50.f;
                        if (d.Magnitude() > most) rel = last + d * (most / d.Magnitude()), fTarget = fShoulder + rel;
                    }
                    last = rel, lastFrame = CTimer::m_FrameCounter;
                }
                CVector fRest = Normalised(chestRight * (0.5f * fs) - chestUp * 0.8f, chestRight * fs);
                CVector fPole = Normalised(at(freeArm[1]) - fShoulder, fRest) * (1.f - own) + fRest * own;
                SolveLimb(m, freeArm, 5, freeHelper, fTarget, fPole, leftGun ? 0 : 1, held);
                CVector fGunDir = Normalised(fPoint - at(freeArm[2]), fDir);
                CVector fIn = Normalised(Cross(worldUp, fGunDir), chestRight * -1.f) * fs;
                CVector fTop = Normalised(fIn * std::sin(kGangsterRoll) + worldUp * std::cos(kGangsterRoll), worldUp);
                AlignHand(m, freeArm + 2, 3, g_gunAxis, leftGun ? g_gunUp : MirrorAxis(g_gunUp), fGunDir, fTop, held);
            }
            if (meet > 0.f) { // the other hand comes to take it, or lets it go
                CVector freeHand = at(freeArm[2]);
                CVector freeTarget = freeHand + (meetAt - chestRight * (0.03f * side) - freeHand) * meet;
                CVector freePole = Normalised(chestRight * (-0.5f * side) - chestUp * 0.8f, chestUp * -1.f);
                CVector fp = Normalised(at(freeArm[1]) - at(freeArm[0]), freePole) * (1.f - 0.5f * meet) + freePole * (0.5f * meet);
                SolveLimb(m, freeArm, 5, freeHelper, freeTarget, fp, leftGun ? 0 : 1, meet);
            }
        }
    }
    // The gun hand closed round the grip, whatever the arm is doing.
    if (g_aim.weapon) CurlFingers(m, leftGun ? left : right, g_curlGrip[0], g_curlGrip[1], ease(g_aim.grip));
    if (g_aim.twin) CurlFingers(m, leftGun ? right : left, g_curlGrip[0], g_curlGrip[1], ease(g_aim.grip)); // and the other gun's hand
    g_aim.hand = at(leftGun ? left[2] : right[2]);
    g_aim.haveHand = true;
    if (g_aim.traceArms && (g_aim.twin || !CrossBody(g_aim.weapon)) && w > 0.5f) { // tests (akimbo): the chest's turn, each arm's aim, and how near each arm comes to his spine
        static unsigned frames = 0;
        if (++frames % 20 == 0) {
            auto segDist = [](CVector p1, CVector q1, CVector p2, CVector q2) { // closest distance between two segments (sampled)
                float best = 1e9f;
                for (int i = 0; i <= 10; i++)
                    for (int j = 0; j <= 10; j++) best = std::fmin(best, ((p1 + (q1 - p1) * (i / 10.f)) - (p2 + (q2 - p2) * (j / 10.f))).Magnitude());
                return best;
            };
            int pelvis = id(1);
            CVector spineLo = pelvis >= 0 ? at(pelvis) : at(spine1), spineHi = at(neck);
            float closest[2];
            CVector dir[2];
            for (int k = 0; k < 2; k++) {
                const int* arm = k ? left : right;
                closest[k] = std::fmin(segDist(at(arm[0]), at(arm[1]), spineLo, spineHi), segDist(at(arm[1]), at(arm[2]), spineLo, spineHi));
                dir[k] = BoneAxis(m[arm[2]], g_gunAxis);
            }
            CVector targetDir = g_aim.armPoint;
            if (!g_aim.twin) { // a single one-handed gun (aim-keep-hand.txt): how near its arm comes to his spine, how far off the gun points
                int k = leftGun ? 1 : 0;
                CVector want = Normalised(g_aim.armPoint - at((k ? left : right)[2]), dir[k]);
                float miss = std::acos(std::clamp(Dot(Normalised(dir[k], want), want), -1.f, 1.f));
                Log("Single trace: %.0f deg off his way of travel, gun in the %s hand %.0f cm from his spine, pointing %.0f deg off the target (%s)",
                    OffTravel(g_aim.point) * 180.f / kPi, k ? "left" : "right", closest[k] * 100.f, miss * 180.f / kPi, g_aim.swap > 0.f ? "changing hands" : "held");
            } else
            Log("Akimbo trace: target %.0f deg round his riding chest (+left), chest turned %.0f deg; right gun points %.0f deg (fires %d), %.0f cm from his spine; "
                "left gun points %.0f deg (fires %d), %.0f cm from his spine",
                ChestYaw(targetDir) * 180.f / kPi, g_aim.chestTurn * 180.f / kPi, ChestYaw(g_aim.chestPos + dir[0] * 10.f) * 180.f / kPi,
                g_aim.handCanFire[0] ? 1 : 0, closest[0] * 100.f, ChestYaw(g_aim.chestPos + dir[1] * 10.f) * 180.f / kPi, g_aim.handCanFire[1] ? 1 : 0, closest[1] * 100.f);
        }
    }
    if (g_aim.traceArms) { // tests: jank (elbows jumping or flipping frame to frame), the front hand off the gun, the stance
        const CVector up(0.f, 0.f, 1.f);
        static CVector lastElbow[2], lastElbowAt[2], lastHandAt[2];
        static bool haveLast = false;
        static float swing[2] = {}, missMax = 0.f;
        static int frames = 0;
        for (int k = 0; k < 2; k++) {
            const int* arm = k ? left : right;
            CVector s = at(arm[0]), h2 = at(arm[2]), e = at(arm[1]);
            CVector line = Normalised(h2 - s, up);
            CVector out = Normalised((e - s) - line * Dot(e - s, line), up); // which way the elbow points
            float jump = haveLast ? std::acos(std::fmin(1.f, std::fmax(-1.f, Dot(out, lastElbow[k])))) * 180.f / kPi : 0.f;
            swing[k] = std::fmax(swing[k], jump);
            // How far the elbow and hand moved, from the shoulder (cm): the
            // way the elbow points swings fast whenever the shoulder-hand
            // line does, so these say whether the elbow itself jumped.
            float elbowCm = haveLast ? ((e - s) - lastElbowAt[k]).Magnitude() * 100.f : 0.f;
            float handCm = haveLast ? ((h2 - s) - lastHandAt[k]).Magnitude() * 100.f : 0.f;
            if (jump > 20.f && g_skate.pose.tick > 0) { // the moment it happens, and what the aim was doing
                CVector cr = g_aim.chestRight, cf = Normalised(Cross(up, cr), CVector(0.f, 1.f, 0.f));
                Log("Elbow jump: %s elbow %.0f deg in a frame, moved %.1f cm (hand %.1f cm) (now out %.2f fwd %.2f up %.2f of the chest; arm %.2f, carry %.2f, hand-over %.2f, gun %d in the %s, %s; grip %.2f m from its shoulder, pulled in %.2f)",
                    k ? "left" : "right", jump, elbowCm, handCm, Dot(out, cr), Dot(out, cf), out.z, g_aim.arm, g_aim.carry, g_aim.swap, g_aim.weapon,
                    leftGun ? "left" : "right", g_skitch.holding ? "skitching" : "riding", g_aim.dbgReach, g_aim.dbgPull);
            }
            lastElbow[k] = out;
            lastElbowAt[k] = e - s, lastHandAt[k] = h2 - s;
        }
        haveLast = true;
        missMax = std::fmax(missMax, g_aim.foreMiss);
        if (++frames % 20 == 0) {
            const float* v = g_skate.pose.velocity;
            CVector travel(v[0], v[1], 0.f);
            const char* belly = "standing";
            if (travel.Magnitude() > 0.5f) {
                CVector fwd = Normalised(Cross(up, g_aim.chestRight), CVector(0.f, 1.f, 0.f));
                belly = Dot(fwd, Cross(Normalised(travel, fwd), up)) > 0.f ? "right" : "left";
            }
            Log("Arm motion: belly faces %s of travel (%.1f m/s), gun %s %s, elbow swing max right %.1f / left %.1f deg per frame, front hand off the gun max %.3f m",
                belly, travel.Magnitude(), TwoHanded(g_aim.weapon) ? "on the" : "in the", leftGun ? "left" : "right", swing[0], swing[1], missMax);
            swing[0] = swing[1] = missMax = 0.f;
        }
    }
    // The barrel's tip, where shots and the gunshot effect start (user
    // 2026-10-11: the flash wasn't at it): GTA's fire offset for the gun, in
    // the hand's frame, on the hand as the gun is drawn there (the left
    // hand's gun is turned half round and shifted: DrawHeldGun).
    // The model's own flash part is its muzzle where it has one (user
    // 2026-10-11, the Desert Eagle's flash wasn't at its barrel: GTA's fire
    // offset for it sits off the model's).
    g_aim.haveMuzzle = false;
    if (g_aim.weapon) {
        if (CWeaponInfo* wi = CWeaponInfo::GetWeaponInfo(static_cast<eWeaponType>(g_aim.weapon), 1)) {
            const RwMatrix& hm = m[leftGun ? left[2] : right[2]];
            CVector o = wi->m_vecFireOffset, flash;
            bool modelFlash = FlashOf(g_skate.ped, g_aim.weapon, flash);
            static int logged = 0;
            if (g_aim.test && modelFlash && logged != g_aim.weapon) { // tests: GTA's fire offset against the model's flash part
                logged = g_aim.weapon;
                Log("Gun %d muzzle: model's flash part at %.3f %.3f %.3f, GTA's fire offset %.3f %.3f %.3f (%.3f m apart)", g_aim.weapon, flash.x, flash.y,
                    flash.z, o.x, o.y, o.z, (flash - o).Magnitude());
            }
            if (modelFlash) o = flash;
            if (leftGun) o = CVector(o.x + 0.04f, -(o.y - 0.05f), -o.z);
            g_aim.muzzle = CVector(hm.pos.x, hm.pos.y, hm.pos.z) + CVector(hm.right.x, hm.right.y, hm.right.z) * o.x +
                           CVector(hm.up.x, hm.up.y, hm.up.z) * o.y + CVector(hm.at.x, hm.at.y, hm.at.z) * o.z;
            g_aim.haveMuzzle = true;
            g_aim.haveMuzzle2 = false;
            if (g_aim.twin) { // akimbo: the other hand's gun, drawn as GTA's left twin (DrawHeldGun)
                const RwMatrix& lm = m[left[2]];
                CVector p = modelFlash ? flash : wi->m_vecFireOffset;
                p = CVector(p.x + 0.04f, -(p.y - 0.05f), -p.z);
                g_aim.muzzle2 = CVector(lm.pos.x, lm.pos.y, lm.pos.z) + CVector(lm.right.x, lm.right.y, lm.right.z) * p.x +
                                CVector(lm.up.x, lm.up.y, lm.up.z) * p.y + CVector(lm.at.x, lm.at.y, lm.at.z) * p.z;
                g_aim.haveMuzzle2 = true;
            }
        }
    }
}

// The gun in his left hand: GTA draws a ped's gun in the right hand only,
// so its own drawing is switched off (m_bRenderWeapon) and the gun is drawn
// here on the left hand, placed as GTA places its twin pistols'. The flag
// is off only while he's drawn: RestoreGunDrawing puts GTA's own value back
// after the world is drawn (drawHudEvent) and when skating stops, so the
// game (cutscenes clear it) never sees ours. It lives in the player's data
// (CWorld::Players), not the ped, so it can't be left behind on a new ped.
//
// Long guns are drawn here in either hand, cut off behind the front of the
// shoulder holding them (user 2026-10-10: stocks poked out through his back
// and shoulder in riding motions): a D3D clip plane across the barrel, so
// the stock looks pressed into the shoulder and nothing shows behind it.
// One plane, two render states and one draw per frame: no cost to speak of.
CPlayerData* g_gunHidden = nullptr; // whose m_bRenderWeapon we cleared
unsigned g_gunWasDrawn = 1;         // its value before

// GTA's own gun drawing off for this frame (while he's drawn).
bool HideGtaGun(CPed* ped) {
    auto* data = static_cast<CPlayerPed*>(ped)->m_pPlayerData;
    if (!data) return false;
    if (!g_gunHidden) {
        g_gunWasDrawn = data->m_bRenderWeapon;
        data->m_bRenderWeapon = 0;
        g_gunHidden = data;
    }
    return true;
}

// How a gun is held, for drawing it (live from g_aim; in a replay as recorded).
struct GunLook {
    int weapon = 0;
    bool left = false, twin = false, noCut = false;
    bool haveCut = false; // AimBody's cut (braced in the shoulder), at cutAt
    CVector cutAt{0.f, 0.f, 0.f};
};

// Draws `gun` in his hand(s) as `look` says (the left hand's turned half round
// and shifted, as GTA's left twin), long guns cut off behind the shoulder.
// flash(slot) lights the gun's own flash part for GTA's hand slot (true = the
// left hand's), before each draw.
template <class Flash>
void RenderGun(RpHAnimHierarchy* h, RwMatrix* m, RpClump* gun, const GunLook& look, Flash flash) {
    bool left = look.left, longGun = TwoHanded(look.weapon);
    int hand = RpHAnimIDGetIndex(h, left ? 34 : 24), shoulder = RpHAnimIDGetIndex(h, left ? 32 : 22);
    if (!gun || hand < 0 || shoulder < 0) return;
    RwFrame* frame = RpClumpGetFrame(gun);
    RwMatrix* wm = RwFrameGetMatrix(frame);
    *wm = m[hand]; // the right hand: as GTA draws it
    if (left) {
        RwV3d xAxis{1.f, 0.f, 0.f}, shift{0.04f, -0.05f, 0.f};
        RwMatrixRotate(wm, &xAxis, 180.f, rwCOMBINEPRECONCAT);
        RwMatrixTranslate(wm, &shift, rwCOMBINEPRECONCAT);
    }
    RwFrameUpdateObjects(frame);
    flash(left);
    auto* device = static_cast<IDirect3DDevice9*>(GetD3DDevice());
    static const bool canClip = [&] {
        D3DCAPS9 caps{};
        return device && SUCCEEDED(device->GetDeviceCaps(&caps)) && caps.MaxUserClipPlanes > 0;
    }();
    bool clip = longGun && canClip && device && !look.noCut;
    if (clip) {
        // Fixed-function (GTA's weapon pipeline): the plane is in world space; kept where a*x+b*y+c*z+d >= 0.
        CVector barrel = Normalised(BoneAxis(m[hand], g_gunAxis), CVector(0.f, 1.f, 0.f));
        // The pump shotgun's long stock, held across his chest with its grip
        // 0.26 m out (StockReach), came out through his back in front of the
        // usual cut (photos 2026-10-11, the brown "slit" in his vest's back):
        // 4 cm further along for it (0.08 and 0.12 looked the same).
        float cut = g_stockCut + (look.weapon == WEAPONTYPE_SHOTGUN ? 0.04f : 0.f);
        CVector at = CVector(m[shoulder].pos.x, m[shoulder].pos.y, m[shoulder].pos.z) + barrel * cut;
        // AimBody's, this frame: braced in the shoulder, just behind the butt
        // (SK_STOCK_CUT over 1 still hides the whole gun, for test photos).
        if (look.haveCut && g_stockCut < 1.f) at = look.cutAt;
        float plane[4] = {barrel.x, barrel.y, barrel.z, -Dot(barrel, at)};
        device->SetClipPlane(0, plane);
        RwD3D9SetRenderState(D3DRS_CLIPPLANEENABLE, D3DCLIPPLANE0);
    }
    RpClumpRender(gun);
    if (clip) RwD3D9SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    if (look.twin) { // akimbo: the same gun again in the left hand, as GTA draws its left twin
        int lh = RpHAnimIDGetIndex(h, 34);
        if (lh >= 0) {
            *wm = m[lh];
            RwV3d xAxis{1.f, 0.f, 0.f}, shift{0.04f, -0.05f, 0.f};
            RwMatrixRotate(wm, &xAxis, 180.f, rwCOMBINEPRECONCAT);
            RwMatrixTranslate(wm, &shift, rwCOMBINEPRECONCAT);
            RwFrameUpdateObjects(frame);
            flash(true); // its own (left hand's) flash
            RpClumpRender(gun);
        }
    }
}

void DrawHeldGun(CPed* ped, RpHAnimHierarchy* h, RwMatrix* m) {
    bool left = g_aim.gunHand == 1, longGun = TwoHanded(g_aim.weapon), twin = g_aim.twin;
    if ((!left && !longGun && !twin) || !ped->m_pWeaponObject || !HideGtaGun(ped)) return;
    int hand = RpHAnimIDGetIndex(h, left ? 34 : 24), shoulder = RpHAnimIDGetIndex(h, left ? 32 : 22);
    if (!g_gunWasDrawn || hand < 0 || shoulder < 0) return; // GTA hides his gun just now (a cutscene)
    auto* gun = reinterpret_cast<RpClump*>(ped->m_pWeaponObject);
    // The gun's shape (the shotguns' pumps, every long gun's barrel line),
    // read once per gun, in play too (2026-10-11: it was only read by the
    // test log below, so in play the pump hand floated and never pumped).
    if (longGun) GunPoints(ped->m_pWeaponObject, g_aim.weapon, ped->m_pGunflashObject);
    static int profiled = 0;
    if (g_aim.test && longGun && profiled != g_aim.weapon) { // tests: the gun's underside along its barrel (gun space, m)
        profiled = g_aim.weapon;
        const std::vector<CVector>& pts = GunPoints(ped->m_pWeaponObject, g_aim.weapon, ped->m_pGunflashObject);
        std::string line;
        char cell[48];
        for (float x = -0.4f; x < 1.01f; x += 0.05f) {
            float y, z;
            if (!GunUnderside(pts, x, y, z)) continue;
            float top = -1e9f;
            for (const CVector& p : pts) if (std::fabs(p.x - x) <= 0.03f) top = std::fmax(top, p.z);
            snprintf(cell, sizeof cell, " %.2f:%.3f..%.3f", x, z, top);
            line += cell;
        }
        Log("Gun %d shape (%zu points; x: bottom..top z):%s", g_aim.weapon, pts.size(), line.c_str());
        line.clear();
        for (float x = 0.2f; x < 0.71f; x += 0.02f) { // the foregrip / pump region, cut from the triangles
            float y, z;
            if (!GunUnderside(pts, x, y, z)) continue;
            snprintf(cell, sizeof cell, " %.2f:%.3f/%.3f", x, z, GunWidth(x, 0.02f));
            line += cell;
        }
        CVector pump(0.f, 0.f, 0.f);
        bool hasPump = PumpOf(g_aim.weapon, pump);
        Log("Gun %d underside (%zu triangles; x: bottom z / width 2 cm up):%s; front hand at %s %.3f %.3f %.3f", g_aim.weapon,
            g_gunShape.tris.size() / 3, line.c_str(), hasPump ? "pump" : "-", pump.x, pump.y, pump.z);
        CVector bore(0.f, 0.f, 0.f), butt(0.f, 0.f, 0.f), shapeBore(0.f, 0.f, 0.f);
        bool haveBore = BoreOf(g_aim.weapon, bore);
        g_boreFromShape = true;
        BoreOf(g_aim.weapon, shapeBore);
        g_boreFromShape = false;
        Log("Gun %d barrel line from its shape %.3f %.3f %.3f (%.0f deg from the one used)", g_aim.weapon, shapeBore.x, shapeBore.y, shapeBore.z,
            std::acos(std::fmin(1.f, std::fmax(-1.f, Dot(Normalised(shapeBore, bore), Normalised(bore, shapeBore))))) * 180.f / kPi);
        int buttKind = ButtOf(g_aim.weapon, butt);
        float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
        for (const CVector& p : pts) {
            const float v[3] = {p.x, p.y, p.z};
            for (int k = 0; k < 3; k++) lo[k] = std::fmin(lo[k], v[k]), hi[k] = std::fmax(hi[k], v[k]);
        }
        Log("Gun %d barrel line %s %.3f %.3f %.3f; rear end (kind %d) %.3f %.3f %.3f; model x %.3f..%.3f y %.3f..%.3f z %.3f..%.3f", g_aim.weapon,
            haveBore ? "" : "(none)", bore.x, bore.y, bore.z, buttKind, butt.x, butt.y, butt.z, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2]);
    }
    // The gun's own flash (a part of its model GTA lights per hand: DoGunFlash's
    // 'left hand' slot is the one SetGunFlashAlpha(true) shows). Always the
    // right hand's before: a gun in the left hand never flashed (user
    // 2026-10-11, akimbo: "no muzzle flash ... from the offhand").
    GunLook look;
    look.weapon = g_aim.weapon, look.left = left, look.twin = twin, look.noCut = g_aim.noCut;
    look.haveCut = g_aim.cutFrame == CTimer::m_FrameCounter, look.cutAt = g_aim.cutAt;
    RenderGun(h, m, gun, look, [&](bool slot) { ped->SetGunFlashAlpha(slot); });
    ped->ResetGunFlashAlpha(); // as GTA does after drawing its weapon
}

// After the world is drawn, and when skating stops: GTA's own value back.
void RestoreGunDrawing() {
    if (!g_gunHidden) return;
    g_gunHidden->m_bRenderWeapon = g_gunWasDrawn;
    g_gunHidden = nullptr;
}

void SkitchArm(RpHAnimHierarchy* h, RwMatrix* m); // skitching, below
void SkitchBody(RpHAnimHierarchy* h, RwMatrix* m);

// Just before CJ renders: his bones take the skater's pose.
// GTA's own arm pose (reloads): GTA animates CJ's skeleton each frame before
// he's drawn, and ApplyRig replaces it with the skater's. While a reload
// plays (UpdateAim starts GTA's reload animation) its arms are kept here and
// put back on the riding body relative to the upper chest (bone 4), mirrored
// when the gun is in his left hand (GTA's animations hold it in the right).
int g_gtaPoseFrames = 0; // tests (gtaanim): frames left before GTA's held pose is measured (LogGunRoll)

struct GtaArms {
    static constexpr int kIds[13] = {4, 21, 22, 23, 24, 25, 26, 31, 32, 33, 34, 35, 36};
    RwMatrix m[13];
    bool have = false;
} g_gtaArms;

// Rotation-and-position of an RW matrix as a 4x4 (columns right, up, at, pos)
// and back, with what the retarget needs.
struct Xf {
    CVector r, u, a, p;
    static Xf Of(const RwMatrix& m) {
        return {CVector(m.right.x, m.right.y, m.right.z), CVector(m.up.x, m.up.y, m.up.z), CVector(m.at.x, m.at.y, m.at.z), CVector(m.pos.x, m.pos.y, m.pos.z)};
    }
    CVector Apply(const CVector& v) const { return r * v.x + u * v.y + a * v.z + p; }
    CVector Turn(const CVector& v) const { return r * v.x + u * v.y + a * v.z; }
    CVector Local(const CVector& v) const { CVector d = v - p; return CVector(Dot(d, r), Dot(d, u), Dot(d, a)); } // orthonormal
    CVector LocalDir(const CVector& v) const { return CVector(Dot(v, r), Dot(v, u), Dot(v, a)); }
};

// GTA's spine too (pelvis, spine, spine1, neck, head), for the minigun's
// whole upper body on the skater's hips (ApplyGtaSpine).
struct GtaSpine {
    static constexpr int kIds[5] = {1, 2, 3, 4, 5};
    RwMatrix m[5];
    bool have = false;
} g_gtaSpine;

void CaptureGtaArms(RpHAnimHierarchy* h, const RwMatrix* m) {
    g_gtaSpine.have = true;
    for (int k = 0; k < 5; k++) {
        int i = RpHAnimIDGetIndex(h, GtaSpine::kIds[k]);
        if (i < 0) g_gtaSpine.have = false;
        else g_gtaSpine.m[k] = m[i];
    }
    g_gtaArms.have = false;
    for (int k = 0; k < 13; k++) {
        int i = RpHAnimIDGetIndex(h, GtaArms::kIds[k]);
        if (i < 0) return;
        g_gtaArms.m[k] = m[i];
    }
    g_gtaArms.have = true;
}

// Puts GTA's arms (both, as GTA's animation has them) on the riding body by
// `weight`; `mirror`: GTA's right arm onto his left and the left onto his
// right, reflected across the chest (a hand's axes mirror with z turned
// over, as the left-hand guns: MirrorAxis).
void ApplyGtaArms(RpHAnimHierarchy* h, RwMatrix* m, float weight, bool mirror) {
    if (!g_gtaArms.have || weight <= 0.f) return;
    int chest = RpHAnimIDGetIndex(h, 4);
    if (chest < 0) return;
    Xf gc = Xf::Of(g_gtaArms.m[0]), oc = Xf::Of(m[chest]);
    // GTA's chest's side axis (left shoulder joint to right), in its own
    // frame (not the clavicles: both start at the middle of his chest).
    CVector lateral = Normalised(gc.LocalDir(Xf::Of(g_gtaArms.m[2]).p - Xf::Of(g_gtaArms.m[8]).p), CVector(1.f, 0.f, 0.f));
    auto reflect = [&](const CVector& v) { return v - lateral * (2.f * Dot(v, lateral)); };
    for (int k = 1; k < 13; k++) {
        int src = mirror ? (k < 7 ? k + 6 : k - 6) : k; // 21..26 <-> 31..36
        Xf g = Xf::Of(g_gtaArms.m[src]);
        // In GTA's chest frame...
        CVector p = gc.Local(g.p), r = gc.LocalDir(g.r), u = gc.LocalDir(g.u), a = gc.LocalDir(g.a);
        if (mirror) {
            // Reflected across the chest; the bone's own axes mapped onto the
            // other side's as the two bones' bind poses mirror (measured, not
            // assumed: a hand turns its z over, the upper arms and forearms
            // don't; z-over for all crossed his arms over his head, photos
            // 2026-10-11).
            int j = (k - 1) % 6, ss = src >= 7, ds = k >= 7;
            const CVector* as = g_bindArm[ss][j];
            const CVector* ad = g_bindArm[ds][j];
            CVector lat = Normalised(g_bindArm[0][1][3] - g_bindArm[1][1][3], CVector(0.f, -1.f, 0.f)); // the skin's side axis
            auto reflectSkin = [&](const CVector& v) { return v - lat * (2.f * Dot(v, lat)); };
            CVector cols[3] = {r, u, a}, out[3];
            for (int kk = 0; kk < 3; kk++) {
                CVector d = reflectSkin(ad[kk]);
                out[kk] = reflect(cols[0] * Dot(as[0], d) + cols[1] * Dot(as[1], d) + cols[2] * Dot(as[2], d));
            }
            p = reflect(p), r = out[0], u = out[1], a = out[2];
        }
        // ...then in ours.
        CVector wp = oc.Apply(p), wr = oc.Turn(r), wu = oc.Turn(u), wa = oc.Turn(a);
        int i = RpHAnimIDGetIndex(h, GtaArms::kIds[k]);
        if (i < 0) continue;
        RwMatrix& b = m[i];
        CVector nr = Normalised(CVector(b.right.x, b.right.y, b.right.z) + (wr - CVector(b.right.x, b.right.y, b.right.z)) * weight, wr);
        CVector nu = CVector(b.up.x, b.up.y, b.up.z) + (wu - CVector(b.up.x, b.up.y, b.up.z)) * weight;
        nu = Normalised(nu - nr * Dot(nu, nr), wu);
        CVector na = Cross(nr, nu);
        if (Dot(na, wa) < 0.f) na = na * -1.f; // keep the bone's own handedness
        CVector np = CVector(b.pos.x, b.pos.y, b.pos.z) + (wp - CVector(b.pos.x, b.pos.y, b.pos.z)) * weight;
        b.right = {nr.x, nr.y, nr.z}, b.up = {nu.x, nu.y, nu.z}, b.at = {na.x, na.y, na.z}, b.pos = {np.x, np.y, np.z};
    }
}

// GTA's upper body on the skater's hips (the minigun: user 2026-10-11,
// "blend his in game animation with it to the skaters legs"): each of the
// spine, spine1, neck and head turned to the way GTA's pose has it relative
// to its pelvis, on his own pelvis, by `weight`; everything above each turns
// with it. (GTA's minigun stance faces his chest well off the gun, ~70 deg:
// put on the riding chest, the gun pointed far off to his side.) ApplyGtaArms
// then puts the arms on, relative to the neck as ever.
// `mirror`: the stance mirrored (the gun on his other hip): each bone's turn
// from the pelvis reflected across the body by the bind poses, as the arms'
// (relative turn Rp^T Rb becomes Fp^T (Rp^T Rb) Fb, F = A^T S A for a bone
// on the middle line: the reflection drops out of the relative turn).
void ApplyGtaSpine(RpHAnimHierarchy* h, RwMatrix* m, float weight, bool mirror) {
    if (!g_gtaSpine.have || weight <= 0.f) return;
    CVector lat = Normalised(g_bindArm[0][1][3] - g_bindArm[1][1][3], CVector(0.f, -1.f, 0.f)); // the skin's side axis
    auto reflect = [&](const CVector& v) { return v - lat * (2.f * Dot(v, lat)); };
    auto flipOf = [&](int k) {
        M3 a{{g_bindSpine[k][0], g_bindSpine[k][1], g_bindSpine[k][2]}};
        M3 sa{{reflect(a.c[0]), reflect(a.c[1]), reflect(a.c[2])}};
        return a.T() * sa;
    };
    auto id = [&](int b) { return RpHAnimIDGetIndex(h, b); };
    int pelvis = id(1);
    if (pelvis < 0) return;
    static const int kAbove[4][20] = {
        {2, 3, 4, 5, 6, 7, 8, 21, 22, 23, 24, 25, 26, 31, 32, 33, 34, 35, 36, 301},
        {3, 4, 5, 6, 7, 8, 21, 22, 23, 24, 25, 26, 31, 32, 33, 34, 35, 36, 301, 302},
        {4, 5, 6, 7, 8},
        {5, 6, 7, 8},
    };
    static const int kCount[4] = {20, 20, 5, 4};
    M3 gPelvis = M3::Of(g_gtaSpine.m[0]);
    for (int k = 1; k < 5; k++) {
        int bone = id(GtaSpine::kIds[k]);
        if (bone < 0) continue;
        M3 rel = gPelvis.T() * M3::Of(g_gtaSpine.m[k]);
        if (mirror) rel = flipOf(0).T() * (rel * flipOf(k));
        M3 want = M3::Of(m[pelvis]) * rel;
        CVector axis;
        float angle = AxisAngle(want * M3::Of(m[bone]).T(), axis) * weight;
        int set[21], n = 0;
        for (int j = 0; j < kCount[k - 1]; j++) {
            if (int i = id(kAbove[k - 1][j]); i >= 0) set[n++] = i;
        }
        if (k == 1) {
            if (int i = id(302); i >= 0) set[n++] = i;
        }
        TurnBonesAbout(m, set, n, CVector(m[bone].pos.x, m[bone].pos.y, m[bone].pos.z), axis, angle);
    }
}

// Tests (gtaanim): how each hand's gun is rolled in GTA's own pose: 0 deg
// upright, +90 its top turned in toward his chest (gangster), -90 out.
void LogGunRoll() {
    if (!g_gtaArms.have) return;
    const RwMatrix* m = g_gtaArms.m; // GTA's pose, captured before the skater's replaced it
    const RwMatrix& chestM = m[0];
    for (int k = 0; k < 2; k++) {
        const RwMatrix& hand = m[k ? 10 : 4]; // bones 34 / 24
        const CVector up(0.f, 0.f, 1.f);
        CVector x = BoneAxis(hand, g_gunAxis), top = BoneAxis(hand, k ? MirrorAxis(g_gunUp) : g_gunUp);
        CVector u = Normalised(up - x * Dot(up, x), up);
        CVector in = CVector(chestM.pos.x - hand.pos.x, chestM.pos.y - hand.pos.y, chestM.pos.z - hand.pos.z);
        in = Normalised(in - x * Dot(in, x) - u * Dot(in, u), Cross(x, u));
        float roll = std::atan2(Dot(top, in), Dot(top, u)) * 180.f / kPi;
        Log("Test: GTA pose %s hand: gun rolled %.0f deg from upright (+ top in toward him), barrel %.0f deg %s", k ? "left" : "right", roll,
            std::asin(std::fmin(1.f, std::fmax(-1.f, x.z))) * 180.f / kPi, x.z >= 0.f ? "up" : "down");
    }
}

// Tests (gtaanim): the animation's key frames as AnimBoneTurn reads them
// against the pose GTA gave him from them (each right-arm joint's turn from
// its parent): about 0 deg proves the reading (plain, or the other way round).
int g_gtaRefGroup = -1, g_gtaRefId = 0;
float g_gtaRefTime = 0.f;
void LogAnimCheck() {
    const CAnimBlendHierarchy* hier = g_gtaArms.have ? GtaAnimation(g_gtaRefGroup, g_gtaRefId) : nullptr;
    if (!hier) {
        Log("Test: key frame check: animation group %d id %d not loaded", g_gtaRefGroup, g_gtaRefId);
        return;
    }
    static const int kTags[3] = {22, 23, 24};
    for (int j = 0; j < 3; j++) {
        Quat q;
        if (!AnimBoneTurn(hier, kTags[j], g_gtaRefTime, q)) {
            Log("Test: key frame check: bone %d has no key frames", kTags[j]);
            continue;
        }
        M3 have = M3::Of(g_gtaArms.m[j + 1]).T() * M3::Of(g_gtaArms.m[j + 2]); // GTA's pose: the bone in its parent's frame
        bool conj = g_recoilConj;
        CVector axis;
        g_recoilConj = false;
        float plain = AxisAngle(QuatMatrix(q).T() * have, axis);
        g_recoilConj = true;
        float other = AxisAngle(QuatMatrix(q).T() * have, axis);
        g_recoilConj = conj;
        Log("Test: key frame check: bone %d at %.3f s: GTA's pose %.1f deg off the key frames read plain, %.1f deg read the other way round", kTags[j],
            g_gtaRefTime, plain * 180.f / kPi, other * 180.f / kPi);
    }
    // The animation's whole course: the gun's barrel (the hand's x) through
    // the arm's joints from the collarbone as GTA posed it, and how far the
    // spine and collarbone turn from the start (deg).
    M3 clav = M3::Of(g_gtaArms.m[1]);
    std::string line;
    char cell[64];
    for (float t = 0.f; t <= hier->m_fTotalTime + 1e-3f; t += 0.05f) {
        Quat q[3], s[4], s0[4];
        static const int kBody[4] = {2, 3, 4, 21};
        bool ok = true;
        for (int j = 0; j < 3; j++) ok = ok && AnimBoneTurn(hier, kTags[j], t, q[j]);
        if (!ok) break;
        CVector barrel = clav * ((QuatMatrix(q[0]) * (QuatMatrix(q[1]) * QuatMatrix(q[2]))) * CVector(1.f, 0.f, 0.f));
        float body[4] = {};
        for (int j = 0; j < 4; j++) {
            CVector axis;
            if (AnimBoneTurn(hier, kBody[j], 0.f, s0[j]) && AnimBoneTurn(hier, kBody[j], t, s[j])) body[j] = AxisAngle(QuatMatrix(s0[j]).T() * QuatMatrix(s[j]), axis) * 180.f / kPi;
        }
        snprintf(cell, sizeof cell, " %.2f:%+.0f/%.0f,%.0f,%.0f,%.0f", t, std::asin(std::fmin(1.f, std::fmax(-1.f, barrel.z))) * 180.f / kPi, body[0], body[1], body[2], body[3]);
        line += cell;
    }
    Log("Test: animation course (time: barrel pitch deg / spine, spine1, neck, collarbone turned deg):%s", line.c_str());
}

// The minigun (user 2026-10-11: "make the minigun work two handed ... blend
// his in game animation with it to the skaters legs"): GTA's own minigun
// pose (its group's fire animation, held: SetMinigunOverlay) gives both
// arms, put on the riding body (ApplyGtaArms); aiming, the chest turns
// toward the target (AimBody) and his upper body (from the upper spine: the
// arms and the gun with it) twists the rest of the way, yaw then pitch, so
// the barrel (the model's flash part's axis) points at the aim; the muzzle
// follows. (Turning the arms alone about his shoulders' middle tore the
// shoulders off the chest: test photos 2026-10-11.)
constexpr float kMinigunMostYaw = 0.9f, kMinigunMostPitch = 0.6f; // rad the upper body may twist past AimBody's chest turn
void MinigunAim(RpHAnimHierarchy* h, RwMatrix* m, float weight) {
    if (g_aim.weapon != WEAPONTYPE_MINIGUN) return;
    auto id = [&](int b) { return RpHAnimIDGetIndex(h, b); };
    bool left = g_aim.gunHand == 1; // the mirrored stance: the gun in his left hand, drawn as GTA's left twin
    int hand = id(left ? 34 : 24), spine1 = id(3);
    if (hand < 0 || spine1 < 0) return;
    int set[21], n = 0;
    for (int b : {3, 4, 5, 6, 7, 8, 21, 22, 23, 24, 25, 26, 31, 32, 33, 34, 35, 36, 301, 302}) {
        if (int i = id(b); i >= 0) set[n++] = i;
    }
    auto at = [&](int i) { return CVector(m[i].pos.x, m[i].pos.y, m[i].pos.z); };
    CVector local, along;
    bool flash = FlashOf(g_skate.ped, WEAPONTYPE_MINIGUN, local, &along);
    if (!flash) local = CVector(1.15f, 0.f, 0.4f), along = CVector(1.f, 0.f, 0.f); // GTA's fire offset
    if (left) along = CVector(along.x, -along.y, -along.z); // the left hand's gun is turned half round its barrel (GunToWorld)
    auto barrel = [&] {
        const RwMatrix& b = m[hand];
        return Normalised(CVector(b.right.x, b.right.y, b.right.z) * along.x + CVector(b.up.x, b.up.y, b.up.z) * along.y +
                          CVector(b.at.x, b.at.y, b.at.z) * along.z, CVector(1.f, 0.f, 0.f));
    };
    if (weight > 0.f && g_aim.havePoint) {
        const CVector up(0.f, 0.f, 1.f);
        CVector pivot = at(spine1);
        CVector want = Normalised(g_aim.armPoint - GunToWorld(m[hand], left, local), barrel());
        float yaw = std::fmin(std::fmax(AngleAbout(barrel(), want, up), -kMinigunMostYaw), kMinigunMostYaw) * weight;
        TurnBonesAbout(m, set, n, pivot, up, yaw);
        CVector now = barrel(), axis = Normalised(Cross(now, up), CVector(1.f, 0.f, 0.f));
        float pitch = std::asin(std::fmin(1.f, std::fmax(-1.f, want.z))) - std::asin(std::fmin(1.f, std::fmax(-1.f, now.z)));
        TurnBonesAbout(m, set, n, pivot, axis, std::fmin(std::fmax(pitch, -kMinigunMostPitch), kMinigunMostPitch) * weight);
        static int traced = 0;
        if (g_aim.traceArms && ++traced % 20 == 0) { // tests: does the barrel point at the aim
            CVector want2 = Normalised(g_aim.armPoint - GunToWorld(m[hand], left, local), barrel());
            Log("Minigun: barrel %.1f deg off the aim (upper body twisted %.0f deg, pitched %.0f deg past the chest's turn, weight %.2f)",
                std::acos(std::fmin(1.f, std::fmax(-1.f, Dot(barrel(), want2)))) * 180.f / kPi, yaw * 180.f / kPi, pitch * 180.f / kPi, weight);
        }
    }
    g_aim.muzzle = GunToWorld(m[hand], left, local);
    g_aim.haveMuzzle = true;
    g_aim.hand = at(hand);
}

// The MP5 carried: GTA's armed idle (the M4's hold, SetArmedIdleOverlay) puts
// the front hand on the M4's handguard, whose underside is ~7 cm over the
// grip hand's line (test "Gun 31 underside": 0.063-0.079 m all along 0.30-
// 0.58); the MP5's is 14-17 cm ("Gun 29 underside", 0.30-0.44 m): the hand
// floated under it (user 2026-10-11). It goes up by the difference, onto the
// MP5's handguard, keeping GTA's hand turn.
constexpr float kM4Underside = 0.07f;
void MP5CarryHand(RpHAnimHierarchy* h, RwMatrix* m, float weight) {
    if (weight <= 0.f || g_aim.weapon != WEAPONTYPE_MP5 || g_gunShape.model != WEAPONTYPE_MP5 || g_gunShape.points.empty()) return;
    bool leftGun = g_aim.gunHand == 1;
    auto id = [&](int b) { return RpHAnimIDGetIndex(h, b); };
    int gunHand = id(leftGun ? 34 : 24), helper = id(leftGun ? 301 : 302);
    int arm[5] = {id(leftGun ? 22 : 32), id(leftGun ? 23 : 33), id(leftGun ? 24 : 34), id(leftGun ? 25 : 35), id(leftGun ? 26 : 36)};
    if (gunHand < 0 || arm[0] < 0 || arm[1] < 0 || arm[2] < 0) return;
    auto at = [&](int i) { return CVector(m[i].pos.x, m[i].pos.y, m[i].pos.z); };
    // The front hand in the gun's frame (the left hand's gun is turned half
    // round and shifted: GunToWorld).
    const RwMatrix& g = m[gunHand];
    CVector d = at(arm[2]) - at(gunHand);
    CVector o(Dot(d, CVector(g.right.x, g.right.y, g.right.z)), Dot(d, CVector(g.up.x, g.up.y, g.up.z)), Dot(d, CVector(g.at.x, g.at.y, g.at.z)));
    if (leftGun) o = CVector(o.x - 0.04f, -o.y + 0.05f, -o.z);
    float x = std::fmin(std::fmax(o.x, 0.30f), 0.44f), y, z; // along the MP5's handguard
    if (!GunUnderside(g_gunShape.points, x, y, z)) return;
    CVector target = GunToWorld(g, leftGun, CVector(x, o.y, o.z + (z - kM4Underside)));
    CVector handX = BoneAxis(m[arm[2]], 0), palm = BoneAxis(m[arm[2]], 1);
    CVector pole = Normalised(at(arm[1]) - at(arm[0]), CVector(0.f, 0.f, -1.f));
    SolveLimb(m, arm, 5, helper, at(arm[2]) + (target - at(arm[2])) * weight, pole, leftGun ? 0 : 1, 1.f);
    AlignHand(m, arm + 2, 3, 0, 1, handX, palm, 1.f);
}

// ------------------------------------------------------------ Hall of Meat
// Bones breaking in bails, as Skate 3's Hall of Meat shows them (user
// 2026-10-11): during a bail each bone's middle is followed step by step; a
// bone that suddenly LOSES speed has hit something. Lost >= kHomBreak in one
// step: broken (red); >= kHomHit: a hard hit (white). The first break slows
// time (GTA's clock, which the Skate engine steps by, so the ragdoll too)
// and shows the X-ray: the screen darkened, his skeleton drawn over him,
// each bone coloured by its worst hit. Visuals only (user: a bail score card
// may come later, off by default); no health lost. Thresholds are ours
// (Skate 3's rules live in its executable): offline scratch impacts.c,
// speed lost in one step: riding/ollie landings <= 7.5, car tumbles 4-7,
// wall bails 9-12 with hands/feet/forearms 13-18.5, a 12 m drop ~28.
// Skate 3's own 19 bones (its "dem_bones" X-ray skeleton, made by Setup from
// the player's game: skate-objects xray\skeleton.skxr, keyed by `piece`),
// each followed between two San Andreas joints.
struct HomBone {
    const char* piece; // Skate's name for it (the skeleton file's)
    const char* name;  // for the log
    int a, b;          // SA bone ids at its ends (b -1: on past `a`, away from `parent`, by `reach` m)
    int parent;
    float reach;
    int link; // the kHomBones entry it joins toward the body's middle (-1: the pelvis)
};
const HomBone kHomBones[] = {
    {"skull", "skull", 8, -1, 5, 0.2f, 1},
    {"neck", "neck", 5, 8, 0, 0.f, 2},
    {"ribcage", "ribcage", 3, 5, 0, 0.f, 3},
    {"lower_spine", "lower spine", 2, 3, 0, 0.f, 4},
    {"hips", "pelvis", 41, 51, 0, 0.f, -1},
    {"bicep_right", "right upper arm", 22, 23, 0, 0.f, 2},
    {"bicep_left", "left upper arm", 32, 33, 0, 0.f, 2},
    {"forearm_right", "right forearm", 23, 24, 0, 0.f, 5},
    {"forearm_left", "left forearm", 33, 34, 0, 0.f, 6},
    {"hand_right", "right hand", 24, 25, 0, 0.f, 7},
    {"hand_left", "left hand", 34, 35, 0, 0.f, 8},
    {"thigh_right", "right thigh", 51, 52, 0, 0.f, 4},
    {"thigh_left", "left thigh", 41, 42, 0, 0.f, 4},
    {"calf_right", "right shin", 52, 53, 0, 0.f, 11},
    {"calf_left", "left shin", 42, 43, 0, 0.f, 12},
    {"ankle_right", "right ankle", 53, 54, 0, 0.f, 13},
    {"ankle_left", "left ankle", 43, 44, 0, 0.f, 14},
    {"toes_right", "right toes", 54, -1, 53, 0.08f, 15},
    {"toes_left", "left toes", 44, -1, 43, 0.08f, 16},
};
constexpr int kHomCount = static_cast<int>(sizeof(kHomBones) / sizeof(kHomBones[0]));
constexpr float kHomHit = 9.f, kHomBreak = 13.f;   // m/s of speed lost in one engine step
constexpr float kHomSlowScale = 0.25f;               // GTA's clock while it's slowed
constexpr ULONGLONG kHomSlowMs = 1200, kHomEaseMs = 300; // real ms: slowed, easing back (the X-ray shows until the bail ends)

// The impact that ends in a bail comes a step or more BEFORE Skate's bail
// state (test 2026-10-11: drops "landed too hard" with nothing recorded):
// speed lost is followed all the time while skating, and a bail takes in the
// last kHomBeforeSteps steps' too. kHomQuietSteps after a car knock (its lift
// moves the body by script) count nothing.
constexpr int kHomBeforeSteps = 12, kHomQuietSteps = 12;
// Skate stops his whole body in the step he lands a big drop (test: every
// bone lost 14-18 m/s at once, all "broken"). Only bones that hit something
// themselves (a point along the bone within kHomTouch of the world, ahead of
// the way it moved: the board under his feet is ~0.1 m thick) count; nothing
// is passed on to the bones next to them (user 2026-10-11: passed on, his
// untouched upper body went white; "make the white bone reaction need an
// actual impact").
constexpr float kHomTouch = 0.25f;
// A hit spread over a few steps counts as one (user 2026-10-13: a fall from
// the pyramid's top onto its slope, a glancing tumble on at 21-24 m/s, lost
// at most 12.8 m/s in any ONE step and broke nothing): the speed a bone lost
// over up to kHomWindow steps (3 = 50 ms; tests: env SK_HOM_WINDOW, 1 = one
// step as before).
constexpr int kHomWindow = 3, kHomWindowMax = 6;
bool g_xrayTestShow = false; // tests (env SK_XRAY_SHOW 1): the X-ray held on for photos

struct HallOfMeat {
    bool inBail = false;
    unsigned long long lastTick = 0, quietUntilTick = 0;
    int have = 0;
    CVector prev[kHomCount], vel[kHomCount];
    CVector past[kHomWindowMax][kHomCount]; // the last steps' velocities (ring; newest at pastAt)
    int pastAt = 0, pastN = 0;
    float worst[kHomCount] = {};
    float worstStep[kHomCount] = {};        // tests: the most lost in ONE step (the old measure), for the bail's log
    float recent[kHomBeforeSteps][kHomCount] = {}; // the last steps' losses (ring)
    float recentStep[kHomBeforeSteps][kHomCount] = {}; // ...the same by one step (tests)
    uint8_t recentSpan[kHomBeforeSteps][kHomCount] = {}; // ...over how many steps it was lost
    int recentAt = 0;
    CVector a[kHomCount], b[kHomCount]; // each bone's ends as last drawn
    RwMatrix joint[64];                 // his bones (ids under 64) as last drawn, for Skate's X-ray bones
    bool haveJoint[64] = {};
    bool posed = false;
    ULONGLONG xrayFrom = 0, slowFrom = 0; // real ms (0: none)
    float savedScale = 1.f;
    bool slowing = false;
    float knock[kHomCount] = {}; // a car hit's impact on each bone (HomCarHit), for the bail that follows
    unsigned long long knockTick = 0;
    bool haveKnock = false;
} g_hom;

bool TestRunning(); // an -sktest run (below)

// Tests: an env switch (read each call; only in -sktest runs).
bool HomEnv(const char* name, char* out, DWORD size) {
    return TestRunning() && GetEnvironmentVariableA(name, out, size) && out[0];
}

int HomWindow() {
    char v[8];
    return HomEnv("SK_HOM_WINDOW", v, sizeof v) ? std::clamp(atoi(v), 1, kHomWindowMax) : kHomWindow;
}

bool HomTrace() {
    char v[8];
    return HomEnv("SK_HOM_TRACE", v, sizeof v) && v[0] != '0';
}

// Record broken bones without starting the slow motion or X-ray.
void HomRecord(int k, float lost, float before, int steps = 1) {
    if (lost <= g_hom.worst[k]) return;
    if (lost >= kHomBreak && g_hom.worst[k] < kHomBreak) {
        if (steps > 1) Log("Hall of Meat: %s broken (lost %.1f of %.1f m/s in %d steps)", kHomBones[k].name, lost, before, steps);
        else Log("Hall of Meat: %s broken (lost %.1f of %.1f m/s in a step)", kHomBones[k].name, lost, before);
    }
    g_hom.worst[k] = lost;
}

// Points along a bone's own length (not its end joints, which it shares
// with the bones next to it): what has to touch for it to take a hit.
void HomBonePoints(int k, CVector (&out)[3]) {
    const CVector &a = g_hom.a[k], &b = g_hom.b[k];
    out[0] = a + (b - a) * 0.2f, out[1] = a + (b - a) * 0.5f, out[2] = a + (b - a) * 0.8f;
}

// A car hit (CheckCarHits, as it knocks him): a moving bone LOSING speed is
// how HomTrack sees impacts, but a car hit throws him, so his bones gain
// speed (and the knock's own lift is ignored, kHomQuietSteps): nothing was
// ever counted (user 2026-10-11: "The car collision still doesn't activate").
// The bones the car's own collision (spheres, boxes, body mesh) reaches
// FIRST, moving on at the speed it hit him with, take that speed (those
// touching within kHomFirstContact of the first); no other bone. Its
// bounding box + 25 cm took in the skull and his whole right side from a
// Landstalker's front (test 2026-10-11). Counted when the bail it starts
// begins (or at once in one).
bool TouchesCollision(const CCollisionData& d, const CVector& p, float r);
constexpr float kHomLimb = 0.08f;          // m, a bone's thickness against the car
constexpr float kHomFirstContact = 0.02f;  // s after the first bone touches
void HomCarHit(CVehicle* car, const CVector& relative) {
    CColModel* col = car->GetColModel();
    if (!g_hom.posed || !car->m_matrix || !col || !col->m_pColData) return;
    const CMatrix& m = *car->m_matrix;
    CVector carAt = m.GetPosition();
    float speed = relative.Magnitude();
    auto touching = [&](int k, float t) { // bone k against the car t seconds on (it moves at `relative` to him)
        CVector at[3];
        HomBonePoints(k, at);
        for (const CVector& p : at) {
            CVector d = p - relative * t - carAt, local(Dot(d, m.GetRight()), Dot(d, m.GetForward()), Dot(d, m.GetUp()));
            if ((local - col->m_boundSphere.m_vecCenter).Magnitude() > col->m_boundSphere.m_fRadius + kHomLimb) continue;
            if (TouchesCollision(*col->m_pColData, local, kHomLimb)) return true;
        }
        return false;
    };
    float first = -1.f;
    for (float t = 0.f; t <= 0.25f && first < 0.f; t += 0.005f)
        for (int k = 0; k < kHomCount && first < 0.f; k++)
            if (touching(k, t)) first = t;
    float felt[kHomCount] = {};
    std::string touched;
    for (int k = 0; first >= 0.f && k < kHomCount; k++) {
        if (!touching(k, first + kHomFirstContact)) continue;
        felt[k] = speed;
        touched += touched.empty() ? kHomBones[k].name : std::string(", ") + kHomBones[k].name;
    }
    if (touched.empty()) { // it hit the board, not him: his feet on it
        for (int k : {15, 16, 17, 18}) felt[k] = speed;
        touched = "none (the board): his feet";
    }
    Log("Hall of Meat: car hit at %.1f m/s; first touching it (%.3f s on): %s", speed, first, touched.c_str());
    for (int k = 0; k < kHomCount; k++) {
        if (g_hom.inBail) HomRecord(k, felt[k], speed);
        g_hom.knock[k] = felt[k];
    }
    g_hom.knockTick = g_skate.pose.tick;
    g_hom.haveKnock = !g_hom.inBail;
}

// GTA's clock back as it was (the slow motion ends, or skating stops).
void HomRestoreTime() {
    if (g_hom.slowing) CTimer::ms_fTimeScale = g_hom.savedScale;
    g_hom.slowing = false, g_hom.slowFrom = 0;
}

void HomLogBail() {
    std::string broke, hit;
    char cell[64];
    for (int k = 0; k < kHomCount; k++) {
        if (g_hom.worst[k] < kHomHit) continue;
        snprintf(cell, sizeof cell, "%s%s %.1f", (g_hom.worst[k] >= kHomBreak ? broke : hit).empty() ? "" : ", ", kHomBones[k].name, g_hom.worst[k]);
        (g_hom.worst[k] >= kHomBreak ? broke : hit) += cell;
    }
    Log("Hall of Meat: bail over; broken: %s; hard hits: %s (speed lost within %d steps, m/s; break %.0f, hit %.0f)", broke.empty() ? "none" : broke.c_str(),
        hit.empty() ? "none" : hit.c_str(), HomWindow(), kHomBreak, kHomHit);
    if (HomTrace()) { // tests: the same bail by the old one-step measure
        std::string step;
        for (int k = 0; k < kHomCount; k++) {
            if (g_hom.worstStep[k] < kHomHit) continue;
            snprintf(cell, sizeof cell, "%s%s %.1f", step.empty() ? "" : ", ", kHomBones[k].name, g_hom.worstStep[k]);
            step += cell;
        }
        Log("Hall of Meat:   in one step: %s", step.empty() ? "none" : step.c_str());
    }
}

// Each drawn frame (ApplyRig, his final pose): the bones' ends for the
// X-ray; in a bail, each new engine step, every bone's speed and what it lost.
void HomTrack(RpHAnimHierarchy* h, RwMatrix* m) {
    auto at = [&](int boneId, bool& ok) {
        int i = RpHAnimIDGetIndex(h, boneId);
        ok = ok && i >= 0;
        return i < 0 ? CVector(0.f, 0.f, 0.f) : CVector(m[i].pos.x, m[i].pos.y, m[i].pos.z);
    };
    bool ok = true;
    for (int k = 0; k < kHomCount; k++) {
        const HomBone& bone = kHomBones[k];
        g_hom.a[k] = at(bone.a, ok);
        if (bone.b >= 0) {
            g_hom.b[k] = at(bone.b, ok);
        } else { // the skull, the toes: on past the joint, away from its parent
            CVector parent = at(bone.parent, ok);
            g_hom.b[k] = g_hom.a[k] + Normalised(g_hom.a[k] - parent, CVector(0.f, 0.f, 1.f)) * bone.reach;
        }
    }
    g_hom.posed = ok;
    if (!ok) return;
    for (int i = 0; i < h->numNodes; i++) {
        int id = h->pNodeInfo[i].nodeID;
        if (id < 0 || id >= 64) continue;
        g_hom.joint[id] = m[i];
        g_hom.haveJoint[id] = true;
    }
    SkFeedback f{};
    bool bail = g_api.feedback(g_session, &f) == 0 && f.state >= 300 && f.state < 400;
    auto record = HomRecord;
    if (bail && !g_hom.inBail) { // a bail begins: the impact just before it counts (and a car's that started it)
        bool knock = g_hom.haveKnock && g_skate.pose.tick < g_hom.knockTick + 60;
        g_hom.haveKnock = false;
        for (int k = 0; k < kHomCount; k++) {
            g_hom.worst[k] = 0.f;
            g_hom.worstStep[k] = 0.f;
            float most = 0.f;
            int span = 1;
            for (int s = 0; s < kHomBeforeSteps; s++) {
                if (g_hom.recent[s][k] > most) most = g_hom.recent[s][k], span = std::max<int>(g_hom.recentSpan[s][k], 1);
                g_hom.worstStep[k] = std::fmax(g_hom.worstStep[k], g_hom.recentStep[s][k]);
            }
            if (knock && g_hom.knock[k] > most) most = g_hom.knock[k], span = 1;
            record(k, most, g_hom.vel[k].Magnitude(), span);
        }
    }
    if (!bail && g_hom.inBail) {
        HomLogBail();
        if (!g_xrayTestShow) g_hom.xrayFrom = 0; // reset out of the bail: the X-ray ends (and the replay records it ended)
    }
    g_hom.inBail = bail;
    unsigned long long tick = g_skate.pose.tick;
    if (g_hom.have && tick == g_hom.lastTick) return; // no new step drawn
    float steps = g_hom.have ? static_cast<float>(tick - g_hom.lastTick) : 1.f;
    g_hom.lastTick = tick;
    bool quiet = tick < g_hom.quietUntilTick;
    // A whole-body jump (Skate's respawn, a reset) isn't an impact.
    if (g_hom.have && (((g_hom.a[3] + g_hom.b[3]) * 0.5f) - g_hom.prev[3]).Magnitude() > 0.5f * steps) g_hom.have = 0;
    if (g_hom.have < 2 || quiet) g_hom.pastN = 0; // no speeds to measure from (start, a jump, a knock's lift)
    g_hom.recentAt = (g_hom.recentAt + 1) % kHomBeforeSteps;
    float lost[kHomCount] = {}, before[kHomCount] = {}, lostStep[kHomCount] = {};
    int span[kHomCount] = {};
    CVector way[kHomCount];
    bool any = false;
    int window = std::min(HomWindow(), g_hom.pastN);
    for (int k = 0; k < kHomCount; k++) {
        CVector mid = (g_hom.a[k] + g_hom.b[k]) * 0.5f;
        if (g_hom.have >= 1) {
            CVector v = (mid - g_hom.prev[k]) * (60.f / std::fmax(steps, 1.f));
            float now = v.Magnitude();
            before[k] = g_hom.vel[k].Magnitude();
            way[k] = Normalised(g_hom.vel[k], CVector(0.f, 0.f, -1.f));
            // The most lost from any of the last `window` steps' speed to now;
            // the way it moved then (into what it hit).
            for (int j = 1; j <= window; j++) {
                const CVector& then = g_hom.past[(g_hom.pastAt - (j - 1) + kHomWindowMax) % kHomWindowMax][k];
                float drop = then.Magnitude() - now;
                if (j == 1) lostStep[k] = std::fmax(0.f, drop);
                if (drop > lost[k]) lost[k] = drop, span[k] = j, before[k] = then.Magnitude(), way[k] = Normalised(then, CVector(0.f, 0.f, -1.f));
            }
            any = any || lost[k] >= kHomHit;
            g_hom.vel[k] = v;
        }
        g_hom.prev[k] = mid;
    }
    if (g_hom.have >= 1 && !quiet) { // this step's velocities join the ring
        g_hom.pastAt = (g_hom.pastAt + 1) % kHomWindowMax;
        for (int k = 0; k < kHomCount; k++) g_hom.past[g_hom.pastAt][k] = g_hom.vel[k];
        g_hom.pastN = std::min(g_hom.pastN + 1, kHomWindowMax);
    }
    float felt[kHomCount] = {};
    if (any) {
        // Touching: a point along the bone has the world just ahead of the way it was moving.
        for (int k = 0; k < kHomCount; k++) {
            if (lost[k] < kHomHit) continue; // too little to count
            CVector at[3];
            HomBonePoints(k, at);
            // Plus the way it moved in a step: the loss shows a step before it's
            // drawn at the ground (25 m drop: feet 0.27-0.36 m up at 19 m/s, 0.32 m a step).
            float reach = kHomTouch + before[k] * steps / 60.f;
            for (const CVector& p : at) {
                CColPoint cp;
                CEntity* hit = nullptr;
                if (CWorld::ProcessLineOfSight(p - way[k] * 0.05f, p + way[k] * reach, cp, hit, true, true, false, true, false, false, false, false)) {
                    felt[k] = lost[k];
                    break;
                }
            }
            if (felt[k] <= 0.f && HomTrace()) { // tests: why it didn't count
                CColPoint cp;
                CEntity* hit = nullptr;
                float gap = CWorld::ProcessLineOfSight(at[1], at[1] + way[k] * 3.f, cp, hit, true, true, false, true, false, false, false, false)
                                ? (cp.m_vecPoint - at[1]).Magnitude() : 99.f;
                Log("Hall of Meat: %s lost %.1f m/s in %d steps, touched nothing (the world %.2f m ahead of its middle, moving %.2f %.2f %.2f; tick %llu)",
                    kHomBones[k].name, lost[k], span[k], gap, way[k].x, way[k].y, way[k].z, static_cast<unsigned long long>(tick));
            }
        }
    }
    for (int k = 0; k < kHomCount; k++) {
        float step = felt[k] > 0.f ? lostStep[k] : 0.f;
        if (bail && felt[k] > 0.f) record(k, felt[k], before[k], span[k]);
        if (bail) g_hom.worstStep[k] = std::fmax(g_hom.worstStep[k], step);
        g_hom.recent[g_hom.recentAt][k] = felt[k];
        g_hom.recentStep[g_hom.recentAt][k] = step;
        g_hom.recentSpan[g_hom.recentAt][k] = static_cast<uint8_t>(span[k]);
    }
    g_hom.have++;
}

// ------------------------------------------------------------------ replays
// Skate 3's replay editor (user 2026-10-12: opened from the pause menu, as
// Skate 3, and BACK while skating; 30 s; "Take ideas and information from
// the .xex of Skate"). The engine keeps its camera's view of the last 30 s
// (sk_replay_*) and films it with Skate 3's own replay cameras; the plugin
// keeps, per engine tick, what it drew: CJ's bones as drawn (aiming arms,
// GTA's reload arms and all), his matrix, the board's joints (sk_board_joints)
// and the cars near him. A replay freezes GTA's world and shows those,
// blended between ticks, through the replay camera; Skate 3's controls
// (its input.cfg "Manual Replay definitions"): A play/stop, RT / LT forward /
// back (pressure = speed), RB / LB a frame, D-pad right/left the next /
// previous camera; B (or BACK) closes it.
constexpr int kReplayBones = 64, kReplayJoints = 48, kReplayCars = 64;
constexpr float kReplayCarRange = 90.f;  // m: the cars kept round him
constexpr float kReplayFrozen = 0.001f;  // GTA's clock while a replay shows (its world holds still)
// Peds (option B part 2, user 2026-10-12): the nearest on foot, each with
// where it stood and GTA's animations on it (exact times: GTA's own replay
// rounds them to 16 ms, choppy in slow motion).
constexpr int kReplayPeds = 96, kReplayPedAnims = 4;
constexpr size_t kReplayStandIns = 96; // at most made for peds GTA deleted before the replay opened
struct ReplayPedAnim {
    int16_t id = 0;
    uint8_t group = 0;
    float time = 0.f, blend = 0.f;
};
struct ReplayPed {
    int ref = -1;
    int16_t model = -1;     // (a stand-in is made of these if GTA deletes the ped before the replay opens)
    bool visible = true;
    uint8_t type = 0;       // ePedType
    float matrix[12];
    uint8_t anims = 0;
    ReplayPedAnim anim[kReplayPedAnims];
};
// Part 3: a projectile in flight (rocket, grenade, molotov, satchel...).
constexpr int kReplayProjectiles = 8;
struct ReplayProjectile {
    int8_t slot = -1;       // GTA's projectile slot (the same rocket from tick to tick)
    uint8_t weapon = 0;
    int16_t model = -1;
    float matrix[12];
    void* trail = nullptr;  // its trail's blueprint (FxSystemBP_c), to make it again
};
// A fire burning (GTA's CFireManager: an explosion's, a molotov's, a car's).
constexpr int kReplayFires = 16;
struct ReplayFire {
    int8_t slot = -1;       // GTA's fire slot
    CVector pos;
    void* look = nullptr;   // its effect's blueprint ("fire", "fire_med", "fire_large")
};
struct ShoeGroundContact {
    float weight = 0.f;
    CVector point{0.f,0.f,0.f}, axis{0.f,0.f,1.f}, plane{0.f,0.f,1.f};
};
ShoeGroundContact g_shoeGroundContacts[2];
constexpr unsigned kReplayCigaretteLimit=96;

struct ReplayCigarettePoint {
    uintptr_t slot;
    float xyz[3];
};

struct ReplayCigaretteSnapshot {
    bool recorded=false;
    unsigned count=0;
    ReplayCigarettePoint points[kReplayCigaretteLimit]{};
};

struct ReplayFrame {
    ReplayCigaretteSnapshot cigarette{};
    unsigned long long tick = 0;
    float ped[12] = {};                   // CJ's matrix: right, forward, up, position
    uint8_t bones = 0, joints = 0, cars = 0;
    float bone[kReplayBones][12];         // his bones as drawn: right, up, at, position
    float joint[kReplayJoints][12];       // the board's joints (affine part of sk_board_joints)
    int carRef[kReplayCars];
    int16_t carModel[kReplayCars];
    uint8_t carColour[kReplayCars][4];
    bool carVisible[kReplayCars];
    float car[kReplayCars][12];           // their matrices, as `ped`
    // Step 5: what the sounds follow (UpdateSounds), Hall of Meat's hits and
    // X-ray (ms since it showed, -1 none), and GTA's clock (its slow motion).
    SkFeedback feedback{};
    SkPushState push{};
    ShoeGroundContact groundContact[2];
    int gripJoint = -1;
    float grips[14]{};
    bool haveFeedback = false;
    float worst[kHomCount] = {};
    int xrayMs = -1;
    float timeScale = 1.f;
    // The gun as drawn then (user 2026-10-12: in a replay the SPAS showed in
    // one hand, GTA's own way, until the replay closed): which gun, which
    // hand(s), the shoulder cut, and its flash per GTA hand slot (0..255).
    int gunModel = -1;      // -1: none drawn
    GunLook gun;
    uint8_t flash[2] = {};
    uint8_t npcs = 0;       // peds round him, including vehicle occupants
    ReplayPed npc[kReplayPeds];
    uint8_t projectiles = 0; // rockets, grenades... in flight round him
    ReplayProjectile projectile[kReplayProjectiles];
    uint8_t fires = 0;
    ReplayFire fire[kReplayFires];
};
void ReplayFitContacts(RpHAnimHierarchy* h, RwMatrix* m, const ReplayFrame& a, const ReplayFrame& b, float w);
// A shot's effects (user 2026-10-12, option B part 1: "the guns also do not
// fire properly" in replays): what Shoot made, made again at its tick.
enum { kShotGun, kShotTrace, kShotImpact, kShotBoom, kShotKinds }; // kShotBoom: an explosion (anyone's: weapon = its type, a = where, smoke = its sound)
struct ReplayShot {
    unsigned long long tick = 0; // 0: not stamped yet (the next tick recorded)
    uint8_t kind = kShotGun;
    int16_t weapon = 0;
    bool smoke = true;           // gun: GTA's muzzle smoke and flash (rockets: the sound only)
    bool blood = false;          // impact: on a ped
    CVector a, b;                // gun: muzzle, way; trace: start, end; impact: point, normal
    float radius = 0.f;          // trace
    uint32_t life = 0;           // trace: ms
    uint8_t alpha = 0;           // trace
    uint8_t surface = 0, amount = 0;
    float light = 0.f;           // impact: GTA's lighting at the point
    float angle = -1.f;          // impact: the hit sound's angle (deg; < 0: none, as GTA's)
};
// GTA's bullet tracers (CBulletTraces::aTraces, 16 at 0xC7C748; plugin-sdk
// keeps the fields private): the replay fills them for its moment.
struct TraceSlot {
    CVector start, end;
    bool exists;
    uint32_t created, life;
    float radius;
    uint8_t alpha;
};
static_assert(sizeof(TraceSlot) == 0x2C, "CBulletTrace's layout");
TraceSlot* GtaTraces() { return reinterpret_cast<TraceSlot*>(0xC7C748); }

// Part 3 (user 2026-10-12: "rockets, grenades and explosions"). GTA's
// explosions (CExplosion::aExplosions, 16 at 0xC88950) and projectiles in
// flight (gaProjectileInfo, 32 at 0xC891A8, objects at 0xC89110), as GTA lays
// them out (plugin-sdk's are private or incomplete).
struct ExplosionSlot {
    int type;
    CVector pos;
    float radius, propagation;
    void *creator, *victim;
    float expire, damage;
    uint8_t active;         // m_nActiveCounter: 0 = a free slot
    bool sound;
    float created;
    uint32_t particlesExpire;
    float visibleDistance, groundZ;
    int fuelTimer;
    CVector fuelDir[3];
    float fuelOffset[3], fuelSpeed[3];
};
static_assert(sizeof(ExplosionSlot) == 0x7C, "CExplosion's layout");
ExplosionSlot* GtaExplosions() { return reinterpret_cast<ExplosionSlot*>(0xC88950); }
struct ProjectileSlot {
    uint32_t weapon;
    void *creator, *victim;
    int destroyTime;
    bool active;
    CVector lastPos;
    FxSystem_c* fx;         // its trail (a rocket's smoke, a molotov's flame)
};
static_assert(sizeof(ProjectileSlot) == 0x24, "CProjectileInfo's layout");
ProjectileSlot* GtaProjectileSlots() { return reinterpret_cast<ProjectileSlot*>(0xC891A8); }
CObject** GtaProjectiles() { return reinterpret_cast<CObject**>(0xC89110); }
struct FireSlot { // CFire (gFireManager.m_aFires, 60 at 0xB71F80)
    uint8_t flags;  // bit 0: burning
    int16_t scriptRef;
    CVector pos;
    void *onFire, *startedBy;
    uint32_t timeToBurn;
    float strength;
    uint8_t generations, removalDist;
    FxSystem_c* fx;
};
static_assert(sizeof(FireSlot) == 0x28, "CFire's layout");
FireSlot* GtaFires() { return reinterpret_cast<FireSlot*>(0xB71F80); }
// An effect a replay made (an explosion's, a projectile's trail): taken away
// when the replay goes back before it, after a while, and on closing.
struct ReplayFx {
    FxSystem_c* fx;
    RwMatrix* follow;       // a trail's: the projectile's spot it rides on (ours)
    int slot;               // a trail's projectile slot (-1: an explosion)
    unsigned long long tick;
    bool stopped;
};

struct ReplayCar {
    int ref;
    int recRef = -1;
    bool standIn = false;
    float matrix[12];
    CVector move, turn;
    bool visible = true;
    uint8_t createdBy = 1;
    bool fadeOut = false;
};
// A ped as it was when the replay opened (put back on closing): where, its
// animations (each one's blend, rate and time), and the ones the replay added.
struct ReplaySavedAnim {
    CAnimBlendAssociation* a;
    float amount, delta, time;
};
struct ReplaySavedPed {
    int ref;
    int recRef;             // the recording's ref (a stand-in's is the deleted ped's)
    bool standIn = false;   // made by the replay for a ped GTA had deleted: removed on closing
    float matrix[12];
    CVector move;
    bool visible;
    uint8_t createdBy;
    bool fadeOut;
    std::vector<ReplaySavedAnim> anims;
    std::vector<CAnimBlendAssociation*> added;
};
// Follow / Tripod / Free (step 3): where each is set.
struct ReplayOwnCam {
    bool placed = false;
    CVector pos;                  // Tripod/Free: where it stands
    float yaw = 0.f, pitch = 0.f; // Free: where it looks; Follow: round him from behind his way, and up
    float dist = 3.5f;            // Follow: how far
};
// A clip (step 5): its camera and how it's set, and its speed.
struct ReplayClip {
    int camera = 0;               // ReplayCam (below)
    int body = 1;                 // where Follow/Tripod point: 0 board, 1 hips, 2 chest, 3 head
    float zoom = 1.f;             // the camera's field of view x this
    float speed = 1.f;            // played at (Skate 3's clip speed)
    int effect = 0;               // Skate 3's clip effect (kReplayEffectNames; 0 none)
    ReplayOwnCam follow, tripod, freeCam;
};
struct Replay {
    std::vector<ReplayFrame> frames; // a ring, oldest at `oldest`
    size_t oldest = 0, count = 0;
    unsigned long long lastTick = 0;
    bool active = false, playing = false;
    float t = 0.f;                   // where it is: ticks from `first`
    unsigned long long first = 0;
    uint32_t span = 0;               // ticks the engine has (its cameras)
    WORD buttons = 0;
    ULONGLONG lastMs = 0;
    float savedScale = 1.f, speed = 0.f;
    bool savedHud = true, savedRadar = false;
    std::vector<ReplayCar> savedCars;
    std::vector<ReplaySavedPed> savedPeds; // part 2: the peds it poses or hides
    // GTA's crowd and traffic go by where CJ is, and a replay moves him to
    // where he was: they'd fade out and delete the live peds and cars (test
    // 2026-10-12: all three test peds deleted) and make new ones round his old
    // spots. While it shows: no new ones, the ones about kept, any made hidden.
    float savedPedDensity = 1.f, savedCarDensity = 1.f;
    std::vector<int> extraPeds, extraCars;
    std::vector<int> openPeds, openCars; // every ped and car there when it opened
    std::vector<ReplayFx> fx;            // part 3: explosions, trails and fires it made
    double shotsAt = 0.0;                // the tick its shots/effects were last shown at (a jump: they go)
    std::vector<int> unlitFires;         // live fires whose effect it took away (made again on closing)
    std::vector<std::pair<CObject*, bool>> hiddenProjectiles; // live ones (held in the air while it shows), and their visibility
    bool test = false;              // tests (`replay speed`): the speed is the script's, not the triggers'
    bool backHeld = false;           // BACK while skating opens it (on the press)
    // Step 3: the engine's cameras filmed so far (0 the game camera as it
    // was, 1-4 Skate 3's replay graphs), filmed when a clip first uses one.
    std::vector<SkReplayCamera> films[5];
    // Step 5, clip markers (Skate 3's Instant Replay Mode: "you divide the
    // Timeline into Clips by placing Clip Markers", one camera and its
    // effects per clip; In / Out points bound what plays).
    std::vector<float> markers;           // where clips meet (ticks from `first`, in order)
    std::vector<ReplayClip> clips;        // markers.size() + 1
    float inPoint = 0.f, outPoint = 0.f;  // what plays (ticks from `first`)
    bool menuOpen = false, hidden = false;
    int menuRow = 0;
    std::string note;                     // a short message on its screen ("Too close to another Marker...")
    ULONGLONG noteUntil = 0;
    int boneIdx[5] = {-1, -1, -1, -1, -1}; // his hierarchy's ankles (2), hips, chest, head
    CamPose shown{};                      // the last pose shown (a new camera starts from it)
    bool haveShown = false, tooFar = false;
    bool soundsOn = false;                // its skate sounds are playing (step 5)
    std::deque<ReplayShot> shots;         // option B: his shots' effects, oldest first
    TraceSlot savedTraces[16] = {};       // GTA's tracers as they were (put back on closing)
} g_replay;

// Shoot: a shot's effect, stamped with the next tick recorded.
void ReplayAddShot(const ReplayShot& s) {
    if (g_replay.shots.size() < 8192) g_replay.shots.push_back(s);
}
bool BoardReady(); // the board, below
void OpenReplay(); // playback, below
void CloseReplay(const char* why);
bool LoadReplayCameras(int camera);
void ReplayTestCommand(const std::string& name, float value);
int ReplayCameraNow();
float g_replayPeriod = 1.f / 60.f; // the engine's tick (s)

// Forgets what was recorded (getting on the board: a replay starts there).
void ReplayClear() {
    g_replay.count = g_replay.oldest = 0;
    g_replay.lastTick = 0;
    g_replay.shots.clear();
    if (g_session) g_api.replay_clear(g_session);
}

void CopyMatrix(const CMatrix& m, float* out) {
    const CVector* c[4] = {&m.GetRight(), &m.GetForward(), &m.GetUp(), &m.GetPosition()};
    for (int k = 0; k < 4; k++) out[k * 3] = c[k]->x, out[k * 3 + 1] = c[k]->y, out[k * 3 + 2] = c[k]->z;
}

bool TestRunning(); // an -sktest run (below)

// Each drawn frame of a new engine tick (ApplyRig, his final pose).
void ReplayRecord(CPed* ped, RpHAnimHierarchy* h, RwMatrix* m) {
    Replay& r = g_replay;
    unsigned long long tick = g_skate.pose.tick;
    if (r.active || tick == r.lastTick) return;
    if (r.frames.empty()) {
        float period = g_api.period(g_session);
        r.frames.resize(static_cast<size_t>(std::ceil(30.f / (period > 0.f ? period : 1.f / 60.f))) + 2);
    }
    if (r.count && tick < r.lastTick) { // the engine started again
        r.count = r.oldest = 0;
        r.shots.erase(std::remove_if(r.shots.begin(), r.shots.end(), [](const ReplayShot& s) { return s.tick != 0; }), r.shots.end());
    }
    r.lastTick = tick;
    size_t cap = r.frames.size();
    ReplayFrame& f = r.frames[(r.oldest + r.count) % cap];
    if (r.count < cap) r.count++;
    else r.oldest = (r.oldest + 1) % cap;
    f.tick = tick;
    f.cigarette.recorded=false;
    f.cigarette.count=0;
    for (auto it = r.shots.rbegin(); it != r.shots.rend() && !it->tick; ++it) it->tick = tick; // this tick's shots
    unsigned long long oldest = r.frames[r.oldest].tick;
    while (!r.shots.empty() && r.shots.front().tick && r.shots.front().tick < oldest) r.shots.pop_front(); // older than the recording
    CopyMatrix(ped->GetMatrix(), f.ped);
    f.bones = static_cast<uint8_t>(std::min(h->numNodes, kReplayBones));
    for (int i = 0; i < f.bones; i++) {
        const RwV3d* c[4] = {&m[i].right, &m[i].up, &m[i].at, &m[i].pos};
        for (int k = 0; k < 4; k++) f.bone[i][k * 3] = c[k]->x, f.bone[i][k * 3 + 1] = c[k]->y, f.bone[i][k * 3 + 2] = c[k]->z;
    }
    f.joints = 0;
    if (BoardReady()) {
        static float joints[kReplayJoints * 16];
        int n = g_api.board_joints(g_session, joints, kReplayJoints);
        if (n > 0 && n <= kReplayJoints) {
            f.joints = static_cast<uint8_t>(n);
            for (int j = 0; j < n; j++)
                for (int k = 0; k < 4; k++)
                    for (int e = 0; e < 3; e++) f.joint[j][k * 3 + e] = joints[j * 16 + k * 4 + e];
        }
    }
    f.haveFeedback = g_api.feedback(g_session, &f.feedback) == 0;
    g_api.push_state(g_session, &f.push);
    std::copy(g_shoeGroundContacts, g_shoeGroundContacts + 2, f.groundContact);
    f.gripJoint = ped->m_aWeapons[ped->m_nSelectedWepSlot].m_eWeaponType == WEAPONTYPE_UNARMED && g_skitch.grab <= 0.f
        ? g_api.replay_grips(g_session, f.grips) : -1;
    std::copy(g_hom.worst, g_hom.worst + kHomCount, f.worst);
    f.xrayMs = g_hom.xrayFrom ? static_cast<int>(std::min<ULONGLONG>(GetTickCount64() - g_hom.xrayFrom, 100000)) : -1;
    f.timeScale = CTimer::ms_fTimeScale;
    auto* data = static_cast<CPlayerPed*>(ped)->m_pPlayerData;
    bool gunShown = data && (g_gunHidden ? g_gunWasDrawn : data->m_bRenderWeapon); // GTA's own flag, before DrawHeldGun cleared it
    f.gunModel = gunShown && ped->m_pWeaponObject ? ped->m_nWeaponModelId : -1;
    f.gun = GunLook{};
    f.gun.weapon = g_aim.weapon, f.gun.left = g_aim.gunHand == 1, f.gun.twin = g_aim.twin, f.gun.noCut = g_aim.noCut;
    f.gun.haveCut = g_aim.cutFrame == CTimer::m_FrameCounter, f.gun.cutAt = g_aim.cutAt;
    const short blendStart = *reinterpret_cast<short*>(0x8D1370); // CPed::m_sGunFlashBlendStart (10000)
    const short slots[2] = {ped->m_nWeaponGunflashAlphaMP1, ped->m_nWeaponGunflashAlphaMP2}; // as SetGunFlashAlpha(false / true)
    for (int k = 0; k < 2; k++) f.flash[k] = static_cast<uint8_t>(slots[k] <= 0 || blendStart <= 0 ? 0 : std::min(255, 350 * slots[k] / blendStart));
    f.cars = 0;
    CVector at = ped->GetPosition();
    static std::vector<std::pair<float, CVehicle*>> traffic;
    traffic.clear();
    for (int i=0; CPools::ms_pVehiclePool && i<CPools::ms_pVehiclePool->m_nSize; ++i) {
        CVehicle* car=CPools::ms_pVehiclePool->GetAt(i);
        if (!car || !car->m_matrix) continue;
        float d=(car->GetPosition()-at).Magnitude();
        if (d<=kReplayCarRange) traffic.push_back({d,car});
    }
    std::sort(traffic.begin(),traffic.end(),[](const auto& a,const auto& b){return a.first<b.first;});
    for (const auto& n:traffic) {
        if(f.cars==kReplayCars) break;
        CVehicle* car=n.second; int k=f.cars++;
        f.carRef[k]=CPools::GetVehicleRef(car);
        f.carModel[k]=static_cast<int16_t>(car->m_nModelIndex);
        f.carVisible[k]=car->bIsVisible;
        const uint8_t colours[]={car->m_nPrimaryColor,car->m_nSecondaryColor,car->m_nTertiaryColor,car->m_nQuaternaryColor};
        std::copy(colours,colours+4,f.carColour[k]);
        CopyMatrix(*car->m_matrix,f.car[k]);
    }
    // Peds and vehicle occupants round him, nearest first: where, and GTA's animations
    // on each (the most blended kReplayPedAnims).
    static std::vector<std::pair<float, CPed*>> around; // ("near" is a Windows macro)
    around.clear();
    for (int i = 0; CPools::ms_pPedPool && i < CPools::ms_pPedPool->m_nSize; i++) {
        CPed* p = CPools::ms_pPedPool->GetAt(i);
        if (!p || p == ped || !p->m_matrix || !p->m_pRwClump) continue;
        float d = (p->GetPosition() - at).Magnitude();
        if (d <= kReplayCarRange) around.push_back({d, p});
    }
    if (around.size() > kReplayPeds) {
        std::partial_sort(around.begin(), around.begin() + kReplayPeds, around.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
        around.resize(kReplayPeds);
    }
    f.npcs = 0;
    for (const auto& n : around) {
        ReplayPed& rp = f.npc[f.npcs++];
        rp.ref = CPools::GetPedRef(n.second);
        rp.visible = n.second->bIsVisible;
        rp.model = static_cast<int16_t>(n.second->m_nModelIndex), rp.type = static_cast<uint8_t>(n.second->m_nPedType);
        CopyMatrix(*n.second->m_matrix, rp.matrix);
        rp.anims = 0;
        for (CAnimBlendAssociation* a = RpAnimBlendClumpGetFirstAssociation(n.second->m_pRwClump); a; a = RpAnimBlendGetNextAssociation(a)) {
            if (a->m_fBlendAmount <= 0.01f) continue;
            ReplayPedAnim pa;
            pa.id = a->m_nAnimId, pa.group = static_cast<uint8_t>(a->m_nAnimGroup), pa.time = a->m_fCurrentTime, pa.blend = a->m_fBlendAmount;
            if (rp.anims < kReplayPedAnims) {
                rp.anim[rp.anims++] = pa;
            } else { // full: it replaces the least blended
                int least = 0;
                for (int k = 1; k < kReplayPedAnims; k++) if (rp.anim[k].blend < rp.anim[least].blend) least = k;
                if (pa.blend > rp.anim[least].blend) rp.anim[least] = pa;
            }
        }
    }
    // Part 3: projectiles in flight round him (anyone's), and explosions that
    // began since the last tick (a slot newly taken, or taken again elsewhere).
    f.projectiles = 0;
    for (int i = 0; i < 32 && f.projectiles < kReplayProjectiles; i++) {
        const ProjectileSlot& s = GtaProjectileSlots()[i];
        CObject* o = GtaProjectiles()[i];
        if (!s.active || !o || !o->m_matrix || (o->GetPosition() - at).Magnitude() > kReplayCarRange * 2.f) continue;
        ReplayProjectile& rp = f.projectile[f.projectiles++];
        rp.slot = static_cast<int8_t>(i), rp.weapon = static_cast<uint8_t>(s.weapon), rp.model = static_cast<int16_t>(o->m_nModelIndex);
        CopyMatrix(*o->m_matrix, rp.matrix);
        rp.trail = s.fx ? s.fx->m_pBlueprint : nullptr;
    }
    f.fires = 0;
    for (int i = 0; i < 60 && f.fires < kReplayFires; i++) {
        const FireSlot& s = GtaFires()[i];
        if (!(s.flags & 1) || (s.pos - at).Magnitude() > kReplayCarRange * 2.f) continue;
        ReplayFire& rf = f.fire[f.fires++];
        rf.slot = static_cast<int8_t>(i), rf.pos = s.pos, rf.look = s.fx ? s.fx->m_pBlueprint : nullptr;
    }
    static struct { bool active; CVector pos; int type; } seen[16] = {};
    for (int i = 0; i < 16; i++) {
        const ExplosionSlot& e = GtaExplosions()[i];
        bool active = e.active != 0;
        bool fresh = active && (!seen[i].active || seen[i].type != e.type || (seen[i].pos - e.pos).Magnitude() > 0.01f);
        seen[i] = {active, e.pos, e.type};
        if (!fresh || (e.pos - at).Magnitude() > kReplayCarRange * 3.f) continue;
        ReplayShot s;
        s.kind = kShotBoom, s.weapon = static_cast<int16_t>(e.type), s.a = e.pos, s.smoke = e.sound;
        s.tick = tick;
        r.shots.push_back(s);
        if (TestRunning()) Log("Replay: explosion type %d recorded at tick %llu, %.1f m from him", e.type, tick, (e.pos - at).Magnitude());
    }
}

// The recorded frames either side of replay tick `tick` and how far between (0..1).
bool ReplayFramesAt(double tick, const ReplayFrame*& a, const ReplayFrame*& b, float& w) {
    Replay& r = g_replay;
    if (!r.count) return false;
    size_t cap = r.frames.size();
    auto at = [&](size_t i) -> const ReplayFrame& { return r.frames[(r.oldest + i) % cap]; };
    size_t lo = 0, hi = r.count - 1;
    if (tick <= at(0).tick) {
        a = b = &at(0), w = 0.f;
        return true;
    }
    if (tick >= at(hi).tick) {
        a = b = &at(hi), w = 0.f;
        return true;
    }
    while (hi - lo > 1) { // at(lo).tick < tick < at(hi).tick
        size_t mid = (lo + hi) / 2;
        (at(mid).tick <= tick ? lo : hi) = mid;
    }
    a = &at(lo), b = &at(hi);
    w = static_cast<float>((tick - a->tick) / static_cast<double>(b->tick - a->tick));
    return true;
}

double ReplayTick() {
    return static_cast<double>(g_replay.first) + g_replay.t;
}

void Lerp12(const float* a, const float* b, float w, float* out) {
    for (int k = 0; k < 12; k++) out[k] = a[k] + (b[k] - a[k]) * w;
}

void ReplayRoot(const float* a,const float* b,float w,double ticks,float* out) {
    if (!b || !skate_replay::Continuous(a,b,ticks,g_replayPeriod)) std::copy(a,a+12,out);
    else skate_render::ReplayAffine12(a,b,w,out);
}

// His bones in a replay (ApplyRig): the recorded pose, blended between ticks.
void ReplayPoseCJ(RpHAnimHierarchy* h, RwMatrix* m) {
    const ReplayFrame *a, *b;
    float w;
    if (!ReplayFramesAt(ReplayTick(), a, b, w)) return;
    int n = std::min({h->numNodes, static_cast<int>(a->bones), static_cast<int>(b->bones)});
    for (int i = 0; i < n; i++) {
        float c[12];
        skate_render::ReplayAffine12(a->bone[i], b->bone[i], w, c);
        m[i].right = {c[0], c[1], c[2]};
        m[i].up = {c[3], c[4], c[5]};
        m[i].at = {c[6], c[7], c[8]};
        m[i].pos = {c[9], c[10], c[11]};
        m[i].flags &= ~0x00020000u;
    }
    ReplayFitContacts(h, m, *a, *b, w);
}

// The replay's own copies of the guns he held (GTA's weapon object is only the
// gun he holds now; swapping it would touch his weapon's state), made when
// first shown, freed when the replay closes.
std::vector<std::pair<int, RpClump*>> g_replayGuns;

RpClump* ReplayGunClump(int model) {
    for (auto& g : g_replayGuns)
        if (g.first == model) return g.second;
    if (model <= 0) return nullptr;
    if (CStreaming::ms_aInfoForModel[model].m_nLoadState != LOADSTATE_LOADED) {
        CStreaming::RequestModel(model, 0); // shown once it streams in
        return nullptr;
    }
    CBaseModelInfo* mi = CModelInfo::GetModelInfo(model);
    auto* clump = mi ? reinterpret_cast<RpClump*>(mi->CreateInstance()) : nullptr;
    if (!clump) return nullptr;
    mi->AddRef();
    g_replayGuns.push_back({model, clump});
    return clump;
}

void ReleaseReplayGuns() {
    for (auto& g : g_replayGuns) {
        if (CBaseModelInfo* mi = CModelInfo::GetModelInfo(g.first)) mi->RemoveRef();
        RpClumpDestroy(g.second);
    }
    g_replayGuns.clear();
}

// His gun in a replay (ApplyRig's replay branch): the one he held at that
// tick, in the hand(s) it was in, with its flash then. GTA's own drawing is
// off (it would draw today's gun in the right hand).
void ReplayDrawGun(CPed* ped, RpHAnimHierarchy* h, RwMatrix* m) {
    const ReplayFrame *a, *b;
    float w;
    if (!ReplayFramesAt(ReplayTick(), a, b, w) || !HideGtaGun(ped) || !g_gunWasDrawn) return;
    const ReplayFrame& f = w < 0.5f ? *a : *b;
    RpClump* gun = f.gunModel > 0 ? ReplayGunClump(f.gunModel) : nullptr;
    if (!gun) return;
    GunLook look = f.gun;
    if (look.haveCut && a->gun.haveCut && b->gun.haveCut) look.cutAt = a->gun.cutAt + (b->gun.cutAt - a->gun.cutAt) * w;
    RwFrame* flashFrame = CClumpModelInfo::GetFrameFromName(gun, "gunflash");
    auto* flashAtomic = flashFrame ? reinterpret_cast<RpAtomic*>(GetFirstObject(flashFrame)) : nullptr;
    RenderGun(h, m, gun, look, [&](bool slot) {
        if (!flashAtomic) return;
        CVehicle::SetComponentAtomicAlpha(flashAtomic, f.flash[slot ? 1 : 0]);
        RpAtomicSetFlags(flashAtomic, f.flash[slot ? 1 : 0] ? rpATOMICRENDER : 0);
    });
    if (flashAtomic) RpAtomicSetFlags(flashAtomic, 0), CVehicle::SetComponentAtomicAlpha(flashAtomic, 0);
}

// Part 3: the replay's own copies of projectile models (a rocket, a grenade),
// made when first shown, freed when it closes (atomic or clump models).
std::vector<std::pair<int, RwObject*>> g_replayObjects;

RwObject* ReplayObject(int model) {
    for (auto& o : g_replayObjects)
        if (o.first == model) return o.second;
    if (model <= 0) return nullptr;
    if (CStreaming::ms_aInfoForModel[model].m_nLoadState != LOADSTATE_LOADED) {
        CStreaming::RequestModel(model, 0);
        return nullptr;
    }
    CBaseModelInfo* mi = CModelInfo::GetModelInfo(model);
    RwObject* obj = mi ? mi->CreateInstance() : nullptr;
    if (!obj) return nullptr;
    mi->AddRef();
    g_replayObjects.push_back({model, obj});
    return obj;
}

void ReleaseReplayObjects() {
    for (auto& o : g_replayObjects) {
        if (CBaseModelInfo* mi = CModelInfo::GetModelInfo(o.first)) mi->RemoveRef();
        if (o.second->type == rpCLUMP) {
            RpClumpDestroy(reinterpret_cast<RpClump*>(o.second));
        } else {
            RpAtomic* atomic = reinterpret_cast<RpAtomic*>(o.second);
            RwFrame* frame = RpAtomicGetFrame(atomic);
            RpAtomicDestroy(atomic);
            if (frame) RwFrameDestroy(frame);
        }
    }
    g_replayObjects.clear();
}

// A recorded matrix (right, forward, up, position) as RenderWare's (right, up = forward, at = up).
void ToRwMatrix(const float* c, RwMatrix* m) {
    m->right = {c[0], c[1], c[2]};
    m->up = {c[3], c[4], c[5]};
    m->at = {c[6], c[7], c[8]};
    m->pos = {c[9], c[10], c[11]};
    RwMatrixUpdate(m);
}

// The recorded projectiles at the replay's moment, each between the ticks
// either side (ApplyRig's replay branch, as he's drawn).
void ReplayDrawProjectiles() {
    const ReplayFrame *a, *b;
    float w;
    if (!ReplayFramesAt(ReplayTick(), a, b, w)) return;
    for (int k = 0; k < a->projectiles; k++) {
        const ReplayProjectile& p = a->projectile[k];
        const float* to = p.matrix;
        for (int j = 0; j < b->projectiles; j++)
            if (b->projectile[j].slot == p.slot && b->projectile[j].model == p.model) to = b->projectile[j].matrix;
        float c[12];
        Lerp12(p.matrix, to, w, c);
        RwObject* obj = ReplayObject(p.model);
        static unsigned long long toldTick = 0;
        if (TestRunning() && a->tick != toldTick && a->tick % 10 == 0) {
            toldTick = a->tick;
            Log("Replay: projectile slot %d (weapon %d, model %d) at %.1f %.1f %.1f: %s%s", p.slot, p.weapon, p.model, c[9], c[10], c[11],
                obj ? (obj->type == rpCLUMP ? "clump drawn" : "atomic drawn") : "MODEL NOT READY", p.trail ? ", has a trail" : ", no trail");
        }
        if (!obj) continue;
        if (obj->type == rpCLUMP) {
            auto* clump = reinterpret_cast<RpClump*>(obj);
            RwFrame* frame = RpClumpGetFrame(clump);
            ToRwMatrix(c, RwFrameGetMatrix(frame));
            RwFrameUpdateObjects(frame);
            RpClumpRender(clump);
        } else {
            auto* atomic = reinterpret_cast<RpAtomic*>(obj);
            RwFrame* frame = RpAtomicGetFrame(atomic);
            if (!frame) continue;
            ToRwMatrix(c, RwFrameGetMatrix(frame));
            RwFrameUpdateObjects(frame);
            RpAtomicRender(atomic);
        }
    }
}

// The effects a replay made: all taken away (rewound, jumped, closed).
void ReplayClearFx() {
    for (ReplayFx& f : g_replay.fx) {
        g_fxMan.DestroyFxSystem(f.fx);
        if (f.follow) RwMatrixDestroy(f.follow);
    }
    g_replay.fx.clear();
}

void SetMatrix(CMatrix& m, const float* c) {
    m.GetRight() = CVector(c[0], c[1], c[2]);
    m.GetForward() = CVector(c[3], c[4], c[5]);
    m.GetUp() = CVector(c[6], c[7], c[8]);
    m.GetPosition() = CVector(c[9], c[10], c[11]);
}

// Relaxed cruising silhouette, fitted to CJ's own segment lengths. This is
// render-only; supported ankles and the native deck remain in place.
void RelaxRidingPose(CPed* ped, RpHAnimHierarchy* h, RwMatrix* m, double poseTime) {
    static double lastTime = 0.0;
    static float blend = 0.f;
    const auto tick = g_skate.pose.tick;
    if (poseTime < lastTime) blend = 0.f;
    const float dt = static_cast<float>(std::clamp(poseTime - lastTime, 0.0, 12.0));
    lastTime = poseTime;
    float support[5] = {};
    SkPushState push{};
    float arms[18] = {};
    g_api.rig_debug(g_session, arms, 18);
    const bool grounded = std::strcmp(g_api.state(g_session), "PhysicsGround") == 0 &&
        g_api.foot_support(g_session, support) == 0 && arms[6] <= 0.01f && arms[15] <= 0.01f &&
        g_api.character_gesture(g_session) < 0 && g_skitch.grab <= 0.f &&
        ped->m_aWeapons[ped->m_nSelectedWepSlot].m_eWeaponType == WEAPONTYPE_UNARMED;
    if (!grounded) { blend = 0.f; return; }
    const bool cruising = g_api.push_state(g_session, &push) == 0 && !push.active &&
        support[0] > 0.99f && support[1] > 0.99f;
    blend = std::clamp(blend + (cruising ? dt / 12.f : -dt / 6.f), 0.f, 1.f);
    char baseline[8] = {};
    if (TestRunning() && GetEnvironmentVariableA("SK_TEST_RIDING_BASELINE", baseline, sizeof baseline) && baseline[0]=='1') return;
    auto id = [&](int b) { return RpHAnimIDGetIndex(h,b); };
    auto at = [&](int i) { return CVector(m[i].pos.x,m[i].pos.y,m[i].pos.z); };
    int legs[2][4] = {{id(41),id(42),id(43),id(44)}, {id(51),id(52),id(53),id(54)}};
    int left[5] = {id(32),id(33),id(34),id(35),id(36)};
    int right[5] = {id(22),id(23),id(24),id(25),id(26)};
    if (id(2)<0 || left[0]<0 || right[0]<0) return;
    for (auto& leg:legs) for (int b:leg) if(b<0) return;
    CVector up = Normalised(CVector(support[2],support[3],support[4]),CVector(0.f,0.f,1.f));
    CVector across = Normalised(at(right[0])-at(left[0]),CVector(1.f,0.f,0.f));
    CVector front = Normalised(Cross(up,across),CVector(0.f,1.f,0.f));
    // Native crouches already provide their own flexion. Fade this addition
    // away by 70 degrees rather than adding another crouch to ollie prep.
    float bend = 0.f;
    for (auto& leg:legs) {
        CVector a=Normalised(at(leg[1])-at(leg[0]),-up), b=Normalised(at(leg[2])-at(leg[1]),-up);
        bend=std::fmax(bend,std::acos(std::clamp(Dot(a,b),-1.f,1.f)));
    }
    float w=blend*blend*(3.f-2.f*blend)*std::clamp((1.22f-bend)/0.35f,0.f,1.f);
    static unsigned long long logged=0;
    if(TestRunning()&&(tick<logged||tick>=logged+60)) {Log("Riding relax: tick %llu blend %.3f bend %.2f weight %.3f",tick,blend,bend*180.f/kPi,w);logged=tick;}
    if(w<=0.f) return;
    RwMatrix feet[2][2]; CVector ankles[2], poles[2]; float lengths[2][2];
    for(int k=0;k<2;++k) {
        ankles[k]=at(legs[k][2]); feet[k][0]=m[legs[k][2]]; feet[k][1]=m[legs[k][3]];
        lengths[k][0]=(at(legs[k][1])-at(legs[k][0])).Magnitude();
        lengths[k][1]=(at(legs[k][2])-at(legs[k][1])).Magnitude();
        poles[k]=Normalised(at(legs[k][1])-(at(legs[k][0])+ankles[k])*0.5f,front);
    }
    CVector shift=(-up*0.065f-front*0.02f)*w;
    for(int i=0;i<h->numNodes;++i) {
        int b=h->pNodeInfo[i].nodeID;
        if(b==0) continue;
        m[i].pos.x+=shift.x; m[i].pos.y+=shift.y; m[i].pos.z+=shift.z;
    }
    for(int k=0;k<2;++k) {
        SolveLimb(m,legs[k],4,-1,ankles[k],poles[k]);
        CVector delta=at(legs[k][2])-ankles[k];
        for(int j=0;j<2;++j) {m[legs[k][2+j]]=feet[k][j];auto& p=m[legs[k][2+j]].pos;p.x+=delta.x;p.y+=delta.y;p.z+=delta.z;}
        if(TestRunning()&&tick==logged) Log("Riding fit: side %d ankle error %.6f segment error %.6f",k,delta.Magnitude(),
            std::fmax(std::fabs((at(legs[k][1])-at(legs[k][0])).Magnitude()-lengths[k][0]),
                      std::fabs((at(legs[k][2])-at(legs[k][1])).Magnitude()-lengths[k][1])));
    }
    // A small forward torso inclination keeps the hips back over the deck.
    std::vector<int> upper;
    for(int i=0;i<h->numNodes;++i) {
        int b=h->pNodeInfo[i].nodeID;
        if((b>=2&&b<=8)||(b>=21&&b<=36)||b==301||b==302) upper.push_back(i);
    }
    TurnBones(m,upper.data(),static_cast<int>(upper.size()),at(id(2)),up,Normalised(up+front*0.09f,up),w);
    for(int side=0;side<2;++side) {
        int* arm=side?right:left;
        if(std::any_of(arm,arm+5,[](int b){return b<0;})) continue;
        CVector outward=across*(side?1.f:-1.f);
        CVector from=Normalised(at(arm[1])-at(arm[0]),-up);
        CVector to=Normalised(-up+outward*0.10f+front*0.035f,-up);
        int helper=id(side?301:302);
        if(helper>=0) TurnBones(m,&helper,1,at(arm[0]),from,to,w);
        TurnBones(m,arm,5,at(arm[0]),from,to,w);
        TurnBones(m,arm+1,4,at(arm[1]),Normalised(at(arm[2])-at(arm[1]),-up),Normalised(-up+front*0.22f+outward*0.06f,-up),w);
    }
}

// Ground anticipation: hinge the upper body at the lower spine, leaving
// pelvis, leg lengths and shoe targets to the native crouch/contact solvers.
void PreparePopPose(CPed* ped, RpHAnimHierarchy* h, RwMatrix* m) {
    static unsigned long long lastTick=0,logged=0;
    static float blend=0.f;
    auto tick=g_skate.pose.tick;
    if(tick<lastTick)blend=0.f;
    float step=static_cast<float>(std::min<unsigned long long>(tick>=lastTick?tick-lastTick:0,6))/6.f;
    lastTick=tick;
    int preparing=g_api.preparing_pop(g_session);
    if(preparing<0)return;
    const char* state=g_api.state(g_session);
    bool allowed=std::strcmp(state,"PhysicsGround")==0||std::strcmp(state,"GroundAnimation")==0||
        std::strcmp(state,"KnownAir")==0||std::strcmp(state,"PhysicsAir")==0;
    float debug[18]={};g_api.rig_debug(g_session,debug,18);
    if(!allowed||g_skitch.grab>0.f||g_api.character_gesture(g_session)>=0||debug[6]>0.01f||debug[15]>0.01f||
        ped->m_aWeapons[ped->m_nSelectedWepSlot].m_eWeaponType!=WEAPONTYPE_UNARMED){blend=0.f;return;}
    auto id=[&](int b){return RpHAnimIDGetIndex(h,b);};
    auto at=[&](int b){return CVector(m[b].pos.x,m[b].pos.y,m[b].pos.z);};
    int spine=id(3),chest=id(4),left=id(32),right=id(22);
    int legs[2][3]={{id(41),id(42),id(43)},{id(51),id(52),id(53)}};
    if(spine<0||chest<0||left<0||right<0)return;
    float bend=0.f;
    for(auto& leg:legs){for(int b:leg)if(b<0)return;
        auto a=Normalised(at(leg[1])-at(leg[0]),CVector(0.f,0.f,-1.f));
        auto b=Normalised(at(leg[2])-at(leg[1]),a);
        bend=std::fmax(bend,std::acos(std::clamp(Dot(a,b),-1.f,1.f)));}
    float target=preparing?std::clamp((bend-0.85f)/1.10f,0.f,1.f):0.f;
    blend+=std::clamp(target-blend,-step,step);
    char baseline[8]={};if(TestRunning()&&GetEnvironmentVariableA("SK_TEST_PREPOP_BASELINE",baseline,sizeof baseline)&&baseline[0]=='1')return;
    if(blend<=0.f)return;
    float support[5]={};if(g_api.foot_support(g_session,support)!=0)return;
    CVector up=Normalised(CVector(support[2],support[3],support[4]),CVector(0.f,0.f,1.f));
    CVector across=at(right)-at(left);across=Normalised(across-up*Dot(across,up),CVector(1.f,0.f,0.f));
    CVector front=Normalised(Cross(up,across),CVector(0.f,1.f,0.f));
    CVector body=Normalised(at(chest)-at(spine),up);
    float before=std::atan2(Dot(body,front),Dot(body,up));
    float extra=std::clamp(55.f*kPi/180.f-before,0.f,30.f*kPi/180.f)*blend;
    CVector desired=Normalised(TurnAbout(body,-across,std::cos(extra),std::sin(extra)),body);
    std::vector<int> upper;
    for(int i=0;i<h->numNodes;++i){int b=h->pNodeInfo[i].nodeID;if((b>=3&&b<=8)||(b>=21&&b<=36)||b==301||b==302)upper.push_back(i);}
    TurnBones(m,upper.data(),static_cast<int>(upper.size()),at(spine),body,desired,1.f);
    if(TestRunning()&&(tick<logged||tick>=logged+15)) {Log("Pre-pop lean: tick %llu preparing %u blend %.3f knee %.2f torso %.2f -> %.2f degrees",tick,static_cast<unsigned>(preparing),blend,bend*180.f/kPi,before*180.f/kPi,(before+extra)*180.f/kPi);logged=tick;}
}

void CurlSkateGrip(CPed* ped, RpHAnimHierarchy* h, RwMatrix* m) {
    if (ped->m_aWeapons[ped->m_nSelectedWepSlot].m_eWeaponType != WEAPONTYPE_UNARMED ||
        g_api.character_gesture(g_session) >= 0) return;
    float arms[18]{};
    if (g_api.rig_debug(g_session, arms, std::size(arms)) < static_cast<int>(std::size(arms))) return;
    const float twoHands=std::min(arms[6],arms[15]);
    for (int side = 0; side < 2; ++side) {
        int id = side == 0 ? 32 : 22; // skate_ffi reports the left arm first
        int chain[5] = {RpHAnimIDGetIndex(h, id), RpHAnimIDGetIndex(h, id + 1),
                        RpHAnimIDGetIndex(h, id + 2), RpHAnimIDGetIndex(h, id + 3),
                        RpHAnimIDGetIndex(h, id + 4)};
        if (chain[2] >= 0) CurlFingers(m, chain, 0.65f+0.14f*twoHands, 0.55f+0.12f*twoHands, arms[side * 9 + 6]);
    }
}

static std::vector<RwMatrix> g_nativeShadowPose;
static RpClump* g_nativeShadowClump = nullptr;
static CPed* g_nativeShadowPed = nullptr;
static unsigned g_nativeShadowFrame = ~0u;
static CVector g_nativeShadowPosition(0.f,0.f,0.f);
static bool g_nativeShadowCapturing = false;

static void CacheNativeShadowPose(
    CPed* ped,
    RpHAnimHierarchy* h,
    const RwMatrix* matrices
) {
    if(g_nativeShadowCapturing ||
        !ped || !h || !matrices ||
        h->numNodes<=0 || h->numNodes>256)
        return;

    g_nativeShadowPose.assign(
        matrices,
        matrices+h->numNodes
    );

    g_nativeShadowPed=ped;
    g_nativeShadowClump=ped->m_pRwClump;
    g_nativeShadowFrame=CTimer::m_FrameCounter;
    g_nativeShadowPosition=ped->GetPosition();
}

static void SubmitNativeBoardShadow(
    CPed* ped,CRealTimeShadow* shadow
);

static bool CaptureBoardWithNativeClump(
    CPed* ped,
    CRealTimeShadow* shadow,
    RwTexture*& texture
);

static bool PrepareReplayNativeBoardPose(CPed* ped);
static void ClearReplayNativeBoardPose();

static RwTexture* ReplayNativeShadowUpdate(
    CRealTimeShadow* shadow,CPed* ped
) {
    if(!shadow)return nullptr;

    if(g_nativeShadowCapturing ||
        !g_skate.active ||
        !g_cfg.animate ||
        !g_rig.ready ||
        !ped ||
        shadow->m_pOwner!=ped ||
        !ped->m_pRwClump ||
        ped->m_pRwClump!=g_rig.clump)
        return shadow->Update();

    // Never reuse the final live gameplay pose in replay.
    g_nativeShadowPose.clear();

    const ReplayFrame *a,*b;
    float w;

    const double tick=ReplayTick();

    if(!ReplayFramesAt(tick,a,b,w))
        return shadow->Update();

    auto* h=GetAnimHierarchyFromSkinClump(
        ped->m_pRwClump
    );

    if(!h ||
        h->numNodes<=0 ||
        h->numNodes>256 ||
        a->bones<h->numNodes ||
        b->bones<h->numNodes)
        return shadow->Update();

    auto* matrices=RpHAnimHierarchyGetMatrixArray(h);

    if(!matrices)return shadow->Update();

    // Confirm GTA has positioned CJ at the recorded root.
    float root[12];

    Lerp12(a->ped,b->ped,w,root);

    const CVector recordedPosition(
        root[9],root[10],root[11]
    );

    const float rootError=
        (ped->GetPosition()-recordedPosition).Magnitude();

    if(!std::isfinite(rootError) || rootError>0.25f) {
        static DWORD lastMismatch=0;
        const DWORD now=GetTickCount();

        if(now-lastMismatch>=2000) {
            lastMismatch=now;

            Log(
                "NativeReplayShadow rootMismatch=%.3f tick=%.3f",
                rootError,tick
            );
        }

        return shadow->Update();
    }

    // Preserve GTA's animation matrices.
    std::vector<RwMatrix> original(
        matrices,
        matrices+h->numNodes
    );

    // Reconstruct the exact recorded character pose.
    ReplayPoseCJ(h,matrices);

    const unsigned previousIntensity=
        shadow->m_nIntensity;

    shadow->m_nIntensity=100;

    static DWORD lastFadeReport=0;
    const DWORD fadeNow=GetTickCount();

    if(fadeNow-lastFadeReport>=1000) {
        lastFadeReport=fadeNow;

        Log(
            "ReplayShadowFade before=%u after=%u tick=%.3f",
            previousIntensity,
            static_cast<unsigned>(shadow->m_nIntensity),
            ReplayTick()
        );
    }

    // Reconstruct the recorded board rather than live joints.
    const bool boardReady=
        PrepareReplayNativeBoardPose(ped);

    g_nativeShadowCapturing=true;

    RwTexture* texture=nullptr;

    bool boardCaptured=false;

    if(boardReady) {
        boardCaptured=CaptureBoardWithNativeClump(
            ped,shadow,texture
        );
    }

    if(!boardCaptured)
        texture=shadow->Update();

    g_nativeShadowCapturing=false;

    std::copy(
        original.begin(),
        original.end(),
        matrices
    );

    // Do not let recorded board positions leak into live play.
    ClearReplayNativeBoardPose();

    static DWORD lastReport=0;
    const DWORD now=GetTickCount();

    char trace[8]={};

    if(GetEnvironmentVariableA(
        "SK_SHADOW_TRACE",trace,sizeof trace
    ) && trace[0]=='1' &&
        now-lastReport>=2000)
    {
        lastReport=now;

        Log(
            "NativeReplayShadow tick=%.3f bones=%d board=%d rootError=%.3f texture=%d",
            tick,
            h->numNodes,
            boardCaptured?1:0,
            rootError,
            texture?1:0
        );
    }

    return texture;
}

static RwTexture* __fastcall NativeShadowUpdateHook(
    CRealTimeShadow* shadow,
    void*
) {
    if(!shadow)return nullptr;

    auto* ped=g_skate.ped;

    if(g_replay.active)
        return ReplayNativeShadowUpdate(shadow,ped);

    if(g_nativeShadowCapturing ||
        !g_skate.active ||
        !g_cfg.animate ||
        !g_rig.ready ||
        g_replay.active ||
        !ped ||
        shadow->m_pOwner!=ped ||
        g_nativeShadowPed!=ped ||
        ped->m_pRwClump!=g_nativeShadowClump ||
        g_nativeShadowPose.empty())
    {
        return shadow->Update();
    }

    const unsigned age=
        CTimer::m_FrameCounter-g_nativeShadowFrame;

    if(age>3)return shadow->Update();

    auto* h=GetAnimHierarchyFromSkinClump(
        ped->m_pRwClump
    );

    if(!h ||
        h->numNodes!=static_cast<int>(
            g_nativeShadowPose.size()
        ))
        return shadow->Update();

    auto* matrices=RpHAnimHierarchyGetMatrixArray(h);

    if(!matrices)return shadow->Update();

    const CVector shift=
        ped->GetPosition()-g_nativeShadowPosition;

    const float distance=shift.Magnitude();

    if(!std::isfinite(distance) || distance>4.f)
        return shadow->Update();

    // Preserve the skeleton GTA supplied.

    std::vector<RwMatrix> original(
        matrices,
        matrices+h->numNodes
    );

    // Publish the last completed skating pose at
    // the character's current world position.

    for(int i=0;i<h->numNodes;++i) {
        matrices[i]=g_nativeShadowPose[i];

        matrices[i].pos.x+=shift.x;
        matrices[i].pos.y+=shift.y;
        matrices[i].pos.z+=shift.z;
    }

    // GTA performs its normal shadow update.

    g_nativeShadowCapturing=true;

    RwTexture* texture=nullptr;

    if(!CaptureBoardWithNativeClump(
        ped,shadow,texture
    )) {
        texture=shadow->Update();
    }

    g_nativeShadowCapturing=false;

    // Determine whether native capture overwrote
    // the supplied animated positions.

    float overwrite=0.f;

    for(int i=0;i<h->numNodes;++i) {
        const RwMatrix& expected=g_nativeShadowPose[i];

        const CVector difference(
            matrices[i].pos.x-expected.pos.x-shift.x,
            matrices[i].pos.y-expected.pos.y-shift.y,
            matrices[i].pos.z-expected.pos.z-shift.z
        );

        overwrite=std::max(
            overwrite,difference.Magnitude()
        );
    }

    // Restore the original skeleton state.

    std::copy(
        original.begin(),
        original.end(),
        matrices
    );

    char trace[8]={};

    // Skateboard is included in the native shadow capture.

    static unsigned lastReport=~0u;

    if(GetEnvironmentVariableA(
        "SK_SHADOW_TRACE",trace,sizeof trace
    ) && trace[0]=='1' &&
        (lastReport==~0u ||
         CTimer::m_FrameCounter-lastReport>=120u))
    {
        lastReport=CTimer::m_FrameCounter;

        Log(
            "NativeShadowPose applied=1 age=%u bones=%d shift=%.3f overwrite=%.5f texture=%d",
            age,
            h->numNodes,
            distance,
            overwrite,
            texture?1:0
        );
    }

    return texture;
}

static void __fastcall ReplayShadowRootHook(
    CPed* ped,
    void*,
    RwV3d& out,
    unsigned int bone,
    bool update
) {
    if(g_replay.active &&
        g_skate.active &&
        ped &&
        ped==g_skate.ped &&
        bone==0 &&
        ped->m_pRwClump)
    {
        const ReplayFrame *a,*b;
        float w;

        auto* h=GetAnimHierarchyFromSkinClump(
            ped->m_pRwClump
        );

        if(h && ReplayFramesAt(ReplayTick(),a,b,w)) {
            const int index=RpHAnimIDGetIndex(h,0);

            if(index>=0 &&
                index<h->numNodes &&
                index<a->bones &&
                index<b->bones)
            {
                float pose[12];

                skate_render::ReplayAffine12(
                    a->bone[index],
                    b->bone[index],
                    w,pose
                );

                const CVector root(
                    pose[9],pose[10],pose[11]
                );

                const float error=
                    (root-ped->GetPosition()).Magnitude();

                if(std::isfinite(error) && error<3.f) {
                    out.x=root.x;
                    out.y=root.y;
                    out.z=root.z;

                    static DWORD lastReport=0;
                    const DWORD now=GetTickCount();

                    if(now-lastReport>=1000) {
                        lastReport=now;

                        Log(
                            "ReplayShadowRoot recorded=1 tick=%.3f error=%.3f",
                            ReplayTick(),error
                        );
                    }

                    return;
                }
            }
        }
    }

    // All ordinary game shadows retain GTA behavior.

    ped->GetBonePosition(out,bone,update);
}

static bool HookReplayShadowRoot() {
    constexpr uintptr_t at=0x707CF1;

    if(reinterpret_cast<uintptr_t>(
        GetModuleHandleW(nullptr)
    )!=0x400000u)
        return false;

    auto* bytes=reinterpret_cast<uint8_t*>(at);

    const uint8_t expected[5]={
        0xE8,0x8A,0xC5,0xED,0xFF
    };

    for(int i=0;i<5;++i) {
        if(bytes[i]!=expected[i])
            return false;
    }

    DWORD protection;

    if(!VirtualProtect(
        bytes,5,PAGE_EXECUTE_READWRITE,&protection
    ))
        return false;

    const int32_t relative=
        static_cast<int32_t>(
            reinterpret_cast<uintptr_t>(
                &ReplayShadowRootHook
            )-(at+5)
        );

    std::memcpy(bytes+1,&relative,4);

    VirtualProtect(
        bytes,5,protection,&protection
    );

    FlushInstructionCache(
        GetCurrentProcess(),bytes,5
    );

    return true;
}

static void __cdecl ReplayNativeProjectionTrace(
    unsigned char type,
    RwTexture* texture,
    const CVector* posn,
    float frontX,float frontY,
    float sideX,float sideY,
    short intensity,
    unsigned char red,
    unsigned char green,
    unsigned char blue,
    float depth,
    bool drawOnWater,
    float scale,
    CRealTimeShadow* shadow,
    bool drawOnBuildings
) {
    auto* ped=g_skate.ped;

    const bool observe=
        g_replay.active &&
        g_skate.active &&
        ped &&
        shadow &&
        shadow->m_pOwner==ped &&
        posn;

    const unsigned before=
        CShadows::ShadowsStoredToBeRendered;

    // Preserve the complete native submission.

    CShadows::StoreShadowToBeRendered(
        type,texture,posn,
        frontX,frontY,
        sideX,sideY,
        intensity,red,green,blue,
        depth,drawOnWater,scale,
        shadow,drawOnBuildings
    );

    if(!observe)return;

    const unsigned after=
        CShadows::ShadowsStoredToBeRendered;

    static DWORD lastReport=0;
    const DWORD now=GetTickCount();

    if(now-lastReport<500)return;

    lastReport=now;

    const CVector relative=
        *posn-ped->GetPosition();

    const CVector camera=
        TheCamera.GetPosition()-ped->GetPosition();

    Log(
        "ReplayNativeProjection tick=%.3f "
        "texture=%d type=%u intensity=%d "
        "rgb=(%u,%u,%u) depth=%.3f scale=%.3f "
        "offset=(%.3f,%.3f,%.3f) "
        "front=(%.3f,%.3f) side=(%.3f,%.3f) "
        "camera=(%.3f,%.3f,%.3f) "
        "buildings=%d water=%d "
        "queue=%u/%u",
        ReplayTick(),
        texture?1:0,
        static_cast<unsigned>(type),
        static_cast<int>(intensity),
        static_cast<unsigned>(red),
        static_cast<unsigned>(green),
        static_cast<unsigned>(blue),
        depth,scale,
        relative.x,relative.y,relative.z,
        frontX,frontY,sideX,sideY,
        camera.x,camera.y,camera.z,
        drawOnBuildings?1:0,
        drawOnWater?1:0,
        before,after
    );
}

static bool HookReplayShadowProjection() {
    constexpr uintptr_t at=0x707F2C;

    if(reinterpret_cast<uintptr_t>(
        GetModuleHandleW(nullptr)
    )!=0x400000u)
        return false;

    auto* bytes=
        reinterpret_cast<uint8_t*>(at);

    // Verified original native submission CALL.

    const uint8_t expected[5]={
        0xE8,0x5F,0xF4,0xFF,0xFF
    };

    for(int i=0;i<5;++i) {
        if(bytes[i]!=expected[i])
            return false;
    }

    DWORD protection;

    if(!VirtualProtect(
        bytes,5,PAGE_EXECUTE_READWRITE,&protection
    ))
        return false;

    const int32_t relative=
        static_cast<int32_t>(
            reinterpret_cast<uintptr_t>(
                &ReplayNativeProjectionTrace
            )-(at+5)
        );

    std::memcpy(bytes+1,&relative,4);

    VirtualProtect(
        bytes,5,protection,&protection
    );

    FlushInstructionCache(
        GetCurrentProcess(),bytes,5
    );

    return true;
}

static bool HookNativeShadowUpdate() {
    constexpr uintptr_t at=0x706B29;

    if(reinterpret_cast<uintptr_t>(
        GetModuleHandleW(nullptr)
    )!=0x400000u)
        return false;

    auto* bytes=reinterpret_cast<uint8_t*>(at);

    // Verified original CALL instruction.
    const uint8_t expected[5]={
        0xE8,0xD2,0xFA,0xFF,0xFF
    };

    for(int i=0;i<5;++i)
        if(bytes[i]!=expected[i])
            return false;

    DWORD protection;

    if(!VirtualProtect(
        bytes,5,PAGE_EXECUTE_READWRITE,&protection
    ))
        return false;

    *reinterpret_cast<int32_t*>(bytes+1)=
        static_cast<int32_t>(
            reinterpret_cast<uintptr_t>(
                &NativeShadowUpdateHook
            )-(at+5)
        );

    VirtualProtect(bytes,5,protection,&protection);

    FlushInstructionCache(
        GetCurrentProcess(),bytes,5
    );

    return true;
}

struct SmokeCapsule {

    CVector a;
    CVector b;

    float radius;

    bool head;
};

struct SmokeCollisionContext {

    const std::vector<SmokeCapsule>* capsules;

    FxSystem_c* owner;

    unsigned inspected=0;
    unsigned corrected=0;
    unsigned headHits=0;
    unsigned bodyHits=0;
    unsigned invalid=0;
};

static bool SmokeParticleLayoutVerified() {

    if(reinterpret_cast<uintptr_t>(
        GetModuleHandleW(nullptr)
    )!=0x400000u)
        return false;

    // Verified against the user's GTA SA executable.

    const unsigned char traversal[]={
        0x53,0x8B,0xD9,0x8B,0x43,
        0x08,0x8A,0x48,0x1B
    };

    const unsigned char ownerCheck[]={
        0x3B,0x5E,0x28,0x75,0x10
    };

    const unsigned char positionX[]={
        0xD9,0x41,0x10,0x56,
        0x8B,0x32,0xD8,0x1E
    };

    const unsigned char positionY[]={
        0xD9,0x41,0x14,0xD8,0x5E,0x08
    };

    const unsigned char positionZ[]={
        0xD9,0x41,0x18,0xD8,0x5E,0x10
    };

    return
        std::memcmp(
            reinterpret_cast<const void*>(0x4AA930),
            traversal,sizeof traversal
        )==0 &&

        std::memcmp(
            reinterpret_cast<const void*>(0x4AA961),
            ownerCheck,sizeof ownerCheck
        )==0 &&

        std::memcmp(
            reinterpret_cast<const void*>(0x4AA9B4),
            positionX,sizeof positionX
        )==0 &&

        std::memcmp(
            reinterpret_cast<const void*>(0x4AA9DF),
            positionY,sizeof positionY
        )==0 &&

        std::memcmp(
            reinterpret_cast<const void*>(0x4AAA09),
            positionZ,sizeof positionZ
        )==0;
}

static bool SmokeFinite(const CVector& v) {

    return std::isfinite(v.x) &&
           std::isfinite(v.y) &&
           std::isfinite(v.z);
}

static std::vector<SmokeCapsule>
BuildSmokeBody(CPed* ped) {

    std::vector<SmokeCapsule> body;

    body.reserve(16);

    if(!ped || !ped->m_pRwClump)
        return body;

    auto* h=GetAnimHierarchyFromSkinClump(
        ped->m_pRwClump
    );

    if(!h)return body;

    auto* m=RpHAnimHierarchyGetMatrixArray(h);

    if(!m)return body;

    auto bone=[&](int id)->const RwMatrix* {

        const int i=RpHAnimIDGetIndex(h,id);

        return i>=0 && i<h->numNodes ?
            &m[i] : nullptr;
    };

    auto pos=[](const RwMatrix* b) {

        return CVector(
            b->pos.x,b->pos.y,b->pos.z
        );
    };

    auto add=[&](
        const CVector& a,
        const CVector& b,
        float radius,
        bool head=false
    ) {

        if(!SmokeFinite(a) || !SmokeFinite(b))
            return;

        if((b-a).Magnitude()>0.9f)
            return;

        body.push_back({a,b,radius,head});
    };

    auto link=[&](int first,int last,float radius) {

        const auto* a=bone(first);
        const auto* b=bone(last);

        if(a && b)
            add(pos(a),pos(b),radius);
    };

    // Head volume measured in Rastafari
    // head-bone local coordinates.

    if(const auto* head=bone(8)) {

        auto transform=[&](float x,float y,float z) {

            return pos(head)+

                CVector(
                    head->right.x,
                    head->right.y,
                    head->right.z
                )*x+

                CVector(
                    head->up.x,
                    head->up.y,
                    head->up.z
                )*y+

                CVector(
                    head->at.x,
                    head->at.y,
                    head->at.z
                )*z;
        };

        add(
            transform(0.005f,-0.035f,0.f),
            transform(0.002f,-0.120f,0.f),
            0.090f,
            true
        );
    }

    // Neck, torso and hips.

    link(4,5,0.100f);
    link(3,4,0.145f);
    link(1,3,0.140f);

    // Shoulders and arms.

    link(4,22,0.095f);
    link(4,32,0.095f);

    link(22,23,0.065f);
    link(23,24,0.055f);

    link(32,33,0.065f);
    link(33,34,0.055f);

    // Thighs and calves.

    link(41,42,0.090f);
    link(42,43,0.065f);

    link(51,52,0.090f);
    link(52,53,0.065f);

    return body;
}

static void __cdecl DeflectSmokeParticle(
    Particle_c* particle,
    int type,
    void** data
) {

    if(!particle || type!=0 || !data || !*data)
        return;

    auto* ctx=static_cast<SmokeCollisionContext*>(
        *data
    );

    ++ctx->inspected;

    auto* bytes=
        reinterpret_cast<unsigned char*>(particle);

    // The particle traversal checks this same
    // owner pointer before calling us.

    FxSystem_c* owner=nullptr;

    std::memcpy(
        &owner,
        bytes+0x28,
        sizeof owner
    );

    if(owner!=ctx->owner) {

        ++ctx->invalid;
        return;
    }

    float xyz[3];

    std::memcpy(
        xyz,
        bytes+0x10,
        sizeof xyz
    );

    CVector p(xyz[0],xyz[1],xyz[2]);

    if(!SmokeFinite(p)) {

        ++ctx->invalid;
        return;
    }

    const CVector original=p;

    bool hitHead=false;
    bool hitBody=false;

    // Resolve up to two overlapping body volumes.

    for(int pass=0;pass<2;++pass) {

        float deepest=0.f;

        CVector bestNormal(0.f,0.f,0.f);

        bool bestHead=false;

        for(const auto& c:*ctx->capsules) {

            const CVector segment=c.b-c.a;

            const float lengthSquared=
                Dot(segment,segment);

            float t=0.f;

            if(lengthSquared>0.000001f) {

                t=std::clamp(
                    Dot(p-c.a,segment)/lengthSquared,
                    0.f,
                    1.f
                );
            }

            const CVector nearest=
                c.a+segment*t;

            const CVector delta=p-nearest;

            const float distance=delta.Magnitude();

            const float radius=c.radius+0.012f;

            if(!std::isfinite(distance) ||
                distance>=radius)
                continue;

            const float penetration=
                radius-distance;

            if(penetration<=deepest)
                continue;

            CVector normal(0.f,0.f,1.f);

            if(distance>0.0001f) {

                normal=delta*(1.f/distance);

            } else if(lengthSquared>0.000001f) {

                normal=Cross(
                    segment,
                    CVector(0.f,0.f,1.f)
                );

                if(normal.Magnitude()<0.0001f)
                    normal=Cross(
                        segment,
                        CVector(1.f,0.f,0.f)
                    );

                normal=Normalised(
                    normal,
                    CVector(0.f,1.f,0.f)
                );
            }

            deepest=penetration;

            bestNormal=normal;

            bestHead=c.head;
        }

        if(deepest<=0.f)
            break;

        p=p+bestNormal*(deepest+0.002f);

        if(bestHead)hitHead=true;
        else hitBody=true;
    }

    const float movement=(p-original).Magnitude();

    if(!SmokeFinite(p) ||
        !std::isfinite(movement) ||
        movement<0.0001f)
        return;

    // Bound the correction against unexpected
    // model geometry or overlapping volumes.

    if(movement>0.20f) {

        p=original+
            (p-original)*(0.20f/movement);
    }

    xyz[0]=p.x;
    xyz[1]=p.y;
    xyz[2]=p.z;

    // Only the verified position fields are written.

    std::memcpy(
        bytes+0x10,
        xyz,
        sizeof xyz
    );

    ++ctx->corrected;

    if(hitHead)++ctx->headHits;
    if(hitBody)++ctx->bodyHits;
}

struct ReplayCigaretteCapture {
    ReplayCigaretteSnapshot* snapshot;
    FxSystem_c* owner;
    unsigned invalid=0;
    unsigned overflow=0;
};

static void __cdecl RecordCigaretteParticle(
    Particle_c* particle,
    int type,
    void** data
) {
    if(!particle || type!=0 || !data || !*data)
        return;

    auto* ctx=static_cast<ReplayCigaretteCapture*>(*data);

    const auto* bytes=
        reinterpret_cast<const unsigned char*>(particle);

    FxSystem_c* owner=nullptr;

    std::memcpy(&owner,bytes+0x28,sizeof owner);

    if(owner!=ctx->owner) {
        ++ctx->invalid;
        return;
    }

    float xyz[3];

    std::memcpy(xyz,bytes+0x10,sizeof xyz);

    if(!std::isfinite(xyz[0]) ||
        !std::isfinite(xyz[1]) ||
        !std::isfinite(xyz[2]))
    {
        ++ctx->invalid;
        return;
    }

    auto& snapshot=*ctx->snapshot;

    if(snapshot.count>=kReplayCigaretteLimit) {
        ++ctx->overflow;
        return;
    }

    auto& point=snapshot.points[snapshot.count++];

    // Store only an opaque particle-slot identifier.
    // It is never dereferenced during replay.

    point.slot=reinterpret_cast<uintptr_t>(particle);

    std::memcpy(point.xyz,xyz,sizeof xyz);
}

static uint32_t CigaretteSnapshotSignature(
    const ReplayCigaretteSnapshot& snapshot
) {
    uint32_t hash=2166136261u;

    for(unsigned i=0;i<snapshot.count;++i) {
        for(int k=0;k<3;++k) {
            uint32_t bits=0;

            std::memcpy(
                &bits,
                &snapshot.points[i].xyz[k],
                sizeof bits
            );

            hash=(hash^bits)*16777619u;
        }
    }

    return hash;
}

static void CaptureReplayCigarette() {

    char enabled[8]={};

    if(!GetEnvironmentVariableA(
        "SK_CIG_REPLAY_RECORD",
        enabled,
        sizeof enabled
    ) || enabled[0]!='1')
        return;

    auto& r=g_replay;

    static DWORD lastRecordReport=0;
    static DWORD lastReplayReport=0;

    const DWORD now=GetTickCount();

    if(r.active) {

        const ReplayFrame* a=nullptr;
        const ReplayFrame* b=nullptr;
        float w=0.f;

        if(!ReplayFramesAt(ReplayTick(),a,b,w))
            return;

        const ReplayFrame* frame=w<0.5f?a:b;

        if(!frame)return;

        const auto& smoke=frame->cigarette;

        if(now-lastReplayReport>=500) {

            lastReplayReport=now;

            Log(
                "ReplayCigaretteAudit tick=%.3f snapshotTick=%llu recorded=%d particles=%u signature=%08X",
                ReplayTick(),
                frame->tick,
                smoke.recorded?1:0,
                smoke.count,
                CigaretteSnapshotSignature(smoke)
            );
        }

        return;
    }

    if(!g_skate.active ||
        !g_skate.ped ||
        g_skate.ped!=FindPlayerPed(-1) ||
        g_skate.ped->m_nModelIndex!=292 ||
        !g_skate.ped->m_pRwClump ||
        r.frames.empty() ||
        !r.count)
        return;

    static const bool layoutOK=
        SmokeParticleLayoutVerified();

    if(!layoutOK)return;

    auto& frame=r.frames[
        (r.oldest+r.count-1)%r.frames.size()
    ];

    if(frame.tick!=g_skate.pose.tick)
        return;

    auto* h=GetAnimHierarchyFromSkinClump(
        g_skate.ped->m_pRwClump
    );

    if(!h)return;

    auto* m=RpHAnimHierarchyGetMatrixArray(h);

    const int headIndex=RpHAnimIDGetIndex(h,8);

    if(!m || headIndex<0 || headIndex>=h->numNodes)
        return;

    const CVector head(
        m[headIndex].pos.x,
        m[headIndex].pos.y,
        m[headIndex].pos.z
    );

    auto* blueprint=g_fxMan.FindFxSystemBP(
        const_cast<char*>("RASTA_CIG_SMOKE")
    );

    if(!blueprint)return;

    auto& snapshot=frame.cigarette;

    snapshot.recorded=true;
    snapshot.count=0;

    ReplayCigaretteCapture capture{
        &snapshot,
        nullptr
    };

    unsigned systems=0;
    unsigned visited=0;

    auto& list=g_fxMan.m_fxSystemList;

    for(auto* fx=list.GetHead();
        fx && visited<4096;
        fx=list.GetNext(fx),++visited)
    {
        if(fx->m_pBlueprint!=blueprint ||
            fx->m_nKillStatus==FX_KILLED ||
            fx->m_nFlags.bLocalParticles)
            continue;

        RwMatrix composite{};

        fx->GetCompositeMatrix(&composite);

        const CVector origin(
            composite.pos.x,
            composite.pos.y,
            composite.pos.z
        );

        const float distance=(origin-head).Magnitude();

        if(!std::isfinite(distance) || distance>0.50f)
            continue;

        ++systems;

        capture.owner=fx;

        fx->ForAllParticles(
            &RecordCigaretteParticle,
            &capture
        );
    }

    if(now-lastRecordReport>=1000) {

        lastRecordReport=now;

        Log(
            "ReplayCigaretteRecord tick=%llu systems=%u particles=%u invalid=%u overflow=%u signature=%08X",
            frame.tick,
            systems,
            snapshot.count,
            capture.invalid,
            capture.overflow,
            CigaretteSnapshotSignature(snapshot)
        );
    }
}

static void UpdateRastaSmoke(CPed* ped) {

    if(!ped || ped!=FindPlayerPed(-1))
        return;

    struct SavedSmoke {

        FxSystem_c* system;
        void* blueprint;

        RwV3d velocity;

        unsigned char depth;

        bool seen;
    };

    static std::vector<SavedSmoke> saved;

    static unsigned lastFrame=~0u;

    const unsigned frame=CTimer::m_FrameCounter;

    if(lastFrame==frame)return;

    lastFrame=frame;

    char enabled[8]={};

    const bool requested=
        GetEnvironmentVariableA(
            "SK_CIG_FLOW",enabled,sizeof enabled
        ) && enabled[0]=='1';

    bool active=
        requested &&
        g_skate.active &&
        ped==g_skate.ped &&
        ped->m_nModelIndex==292 &&
        !g_replay.active &&
        ped->m_pRwClump;

    if(!active && saved.empty())
        return;

    CVector head(0.f,0.f,0.f);

    if(active) {

        auto* h=GetAnimHierarchyFromSkinClump(
            ped->m_pRwClump
        );

        if(!h) {

            active=false;

        } else {

            const int index=RpHAnimIDGetIndex(h,8);

            auto* m=RpHAnimHierarchyGetMatrixArray(h);

            if(!m || index<0 || index>=h->numNodes) {

                active=false;

            } else {

                head=CVector(
                    m[index].pos.x,
                    m[index].pos.y,
                    m[index].pos.z
                );
            }
        }
    }

    auto* cigarette=g_fxMan.FindFxSystemBP(
        const_cast<char*>("RASTA_CIG_SMOKE")
    );

    auto* exhale=g_fxMan.FindFxSystemBP(
        const_cast<char*>("RSEXHL")
    );

    CVector airflow(0.f,0.f,0.f);

    if(active) {

        const float* v=g_skate.pose.velocity;

        if(std::isfinite(v[0]) &&
            std::isfinite(v[1]))
        {
            // Smoke inherits a small amount of
            // the rider's horizontal velocity.

            airflow=CVector(
                v[0]*0.08f,
                v[1]*0.08f,
                0.f
            );

            const float speed=airflow.Magnitude();

            if(speed>0.55f)
                airflow=airflow*(0.55f/speed);
        }

        airflow.z=0.05f;
    }

    for(auto& state:saved)
        state.seen=false;

    unsigned found=0;
    unsigned affected=0;
    unsigned localParticles=0;
    unsigned restored=0;

    float nearest=999.f;

    char collisionSetting[8]={};

    const bool collisionRequested=
        active &&
        GetEnvironmentVariableA(
            "SK_CIG_COLLISION",
            collisionSetting,
            sizeof collisionSetting
        ) && collisionSetting[0]=='1';

    static const bool layoutOK=
        SmokeParticleLayoutVerified();

    const auto capsules=
        collisionRequested && layoutOK ?
        BuildSmokeBody(ped) :
        std::vector<SmokeCapsule>{};

    SmokeCollisionContext collision{
        &capsules,
        nullptr
    };

    auto& list=g_fxMan.m_fxSystemList;

    unsigned visited=0;

    for(auto* fx=list.GetHead();
        fx && visited<4096;
        fx=list.GetNext(fx),++visited)
    {
        auto it=std::find_if(
            saved.begin(),saved.end(),
            [&](const SavedSmoke& state) {

                return state.system==fx &&
                    state.blueprint==fx->m_pBlueprint;
            }
        );

        const bool target=
            fx->m_pBlueprint &&
            (
                fx->m_pBlueprint==cigarette ||
                fx->m_pBlueprint==exhale
            );

        bool eligible=false;

        if(target) {

            ++found;

            if(active &&
                fx->m_nKillStatus!=FX_KILLED)
            {
                RwMatrix composite{};

                fx->GetCompositeMatrix(&composite);

                const CVector origin(
                    composite.pos.x,
                    composite.pos.y,
                    composite.pos.z
                );

                const float distance=
                    (origin-head).Magnitude();

                if(std::isfinite(distance)) {

                    nearest=std::min(nearest,distance);

                    eligible=distance<0.50f;
                }
            }
        }

        if(!eligible) {

            if(it!=saved.end()) {

                fx->SetVelAdd(&it->velocity);

                fx->SetZTestEnable(it->depth);

                ++restored;
            }

            continue;
        }

        if(it==saved.end()) {

            saved.push_back({
                fx,
                fx->m_pBlueprint,
                {
                    fx->m_vecVelAdd.x,
                    fx->m_vecVelAdd.y,
                    fx->m_vecVelAdd.z
                },
                static_cast<unsigned char>(
                    fx->m_nFlags.bZTestEnabled
                ),
                true
            });

            it=saved.end()-1;
        }

        it->seen=true;

        // Respect GTA's scene depth buffer.

        fx->SetZTestEnable(1);

        // Do not reinterpret existing local-space
        // particles as world-space particles.

        if(fx->m_nFlags.bLocalParticles) {

            ++localParticles;

            fx->SetVelAdd(&it->velocity);

        } else {

            RwV3d velocity{

                it->velocity.x+airflow.x,

                it->velocity.y+airflow.y,

                it->velocity.z+airflow.z
            };

            fx->SetVelAdd(&velocity);
        }

        if(!capsules.empty() &&
            !fx->m_nFlags.bLocalParticles)
        {
            collision.owner=fx;

            fx->ForAllParticles(
                &DeflectSmokeParticle,
                &collision
            );
        }

        ++affected;
    }

    static DWORD lastCollisionReport=0;

    const DWORD collisionNow=GetTickCount();

    if(std::getenv("SK_CIG_TRACE") &&
        collisionRequested &&
        collisionNow-lastCollisionReport>=1000)
    {
        lastCollisionReport=collisionNow;

        Log(
            "RastaCollision layout=%d capsules=%zu particles=%u corrected=%u head=%u body=%u invalid=%u",
            layoutOK?1:0,
            capsules.size(),
            collision.inspected,
            collision.corrected,
            collision.headHits,
            collision.bodyHits,
            collision.invalid
        );
    }

    saved.erase(
        std::remove_if(
            saved.begin(),saved.end(),
            [](const SavedSmoke& state) {
                return !state.seen;
            }
        ),
        saved.end()
    );

    char trace[8]={};

    static DWORD lastReport=0;

    const DWORD now=GetTickCount();

    if(GetEnvironmentVariableA(
        "SK_CIG_TRACE",trace,sizeof trace
    ) && trace[0]=='1' &&
        now-lastReport>=1000)
    {
        lastReport=now;

        Log(
            "RastaSmoke active=%d cigaretteBP=%d exhaleBP=%d found=%u affected=%u local=%u restored=%u nearest=%.3f airflow=(%.3f,%.3f,%.3f)",
            active?1:0,
            cigarette?1:0,
            exhale?1:0,
            found,
            affected,
            localParticles,
            restored,
            nearest,
            airflow.x,
            airflow.y,
            airflow.z
        );
    }
}

void ApplyRig(CPed* ped) {
    if (!g_cfg.animate || !g_skate.active || ped != g_skate.ped || !g_rig.ready) return;
    if (g_replay.active) { // a replay: the pose recorded then
        RpHAnimHierarchy* h = ped->m_pRwClump == g_rig.clump ? GetAnimHierarchyFromSkinClump(ped->m_pRwClump) : nullptr;
        if (!h) return;
        RwMatrix* m = RpHAnimHierarchyGetMatrixArray(h);
        ReplayPoseCJ(h, m);
        for (int i = 0; i < h->numNodes; i++) { // the X-ray's bones (DrawReplayXray) on the pose replayed
            int id = h->pNodeInfo[i].nodeID;
            if (id >= 0 && id < 64) g_hom.joint[id] = m[i], g_hom.haveJoint[id] = true;
        }
        ReplayDrawGun(ped, h, m);
        ReplayDrawProjectiles();
        return;
    }
    if (ped->m_pRwClump != g_rig.clump) { // clothes changed: set up again next time he gets on
        g_rig.ready = false;
        return;
    }
    RpHAnimHierarchy* h = GetAnimHierarchyFromSkinClump(ped->m_pRwClump);
    if (!h || h->numNodes != g_rig.bones) return;
    if (g_api.rig_pose(g_session, g_rig.matrices.data(), static_cast<uint32_t>(g_rig.bones)) != g_rig.bones) {
        if (!g_rig.failedLogged) Log("sk_rig_pose failed: %s", g_api.last_error());
        g_rig.failedLogged = true;
        return;
    }
    RwMatrix* m = RpHAnimHierarchyGetMatrixArray(h);
    // GTA's own pose, before the skater's replaces it: a reload's arms.
    bool referencePose = g_aim.test && g_gtaPoseFrames > 0; // tests (gtaanim): GTA's own pose, measured
    // A long gun carried (not aimed): GTA's own armed hold, the arms round the
    // front of his body (user 2026-10-11, the pump shotgun's hand came out
    // through his side: "have his arm wrap around the front of the body, as
    // he does when walking with it in-game"). GTA poses him in its armed
    // idle while he holds one; off while skitching (one hand on the car).
    auto easeK = [](float x) { x = std::fmin(1.f, std::fmax(0.f, x)); return x * x * (3.f - 2.f * x); };
    float carryGta = TwoHanded(g_aim.weapon) ? easeK(g_aim.carry) * (1.f - (g_aim.havePoint ? easeK(g_aim.arm) : 0.f)) * (1.f - easeK(g_skitch.grab)) : 0.f;
    // The minigun: GTA's own two-handed hold whenever he has it on the board
    // (SetMinigunOverlay plays it; not while one hand is on a car).
    float minigunW = g_aim.weapon == WEAPONTYPE_MINIGUN && g_aim.minigunPose ? easeK(g_aim.grip) * (1.f - easeK(g_skitch.grab)) : 0.f;
    {   // Changing sides (the stance mirrored): GTA's hold eases out to the
        // hands meeting before his chest (AimBody) and back in on the other side.
        float p = g_aim.swap, meet = p <= 0.f ? 0.f : p < 0.5f ? easeK(p * 2.f) : easeK((1.f - p) * 2.f);
        minigunW *= 1.f - meet;
    }
    if (g_aim.reload > 0.f || carryGta > 0.f || g_aim.throwW > 0.f || minigunW > 0.f || referencePose) CaptureGtaArms(h, m);
    else g_gtaArms.have = false;
    if (referencePose && g_gtaArms.have) { // tests: did GTA pose him this frame, or is this the pose drawn last frame?
        const RwMatrix& rh = g_gtaArms.m[4];
        float same = (CVector(rh.pos.x, rh.pos.y, rh.pos.z) - g_drawnHand[0]).Magnitude();
        if (g_gtaPoseFrames == 10) Log("Test: GTA's right wrist %.3f m from the one drawn last frame (0: GTA didn't pose him)", same);
    }
    if (referencePose && ++g_gtaPoseFrames == 20) LogGunRoll(), LogAnimCheck();
    for (int i = 0; i < g_rig.bones; i++) {
        const float* c = &g_rig.matrices[static_cast<size_t>(i) * 16];
        m[i].right = {c[0], c[1], c[2]};
        m[i].up = {c[4], c[5], c[6]};
        m[i].at = {c[8], c[9], c[10]};
        m[i].pos = {c[12], c[13], c[14]};
        m[i].flags &= ~0x00020000u; // rwMATRIXINTERNALIDENTITY: these are never identity
    }
    if (g_aim.test && g_jitterTrace) { // tests: where his hips are drawn this frame, against the pose the camera followed
        int hips = RpHAnimIDGetIndex(h, 1);
        const float* r = g_skate.pose.root;
        if (hips >= 0) Log("R %llu %.4f %.4f %.4f %.4f %.4f %.4f", static_cast<unsigned long long>(g_skate.pose.tick), m[hips].pos.x, m[hips].pos.y,
                           m[hips].pos.z, r[12], r[13], r[14]);
    }
    float poseContacts[3]{};
    g_api.pose_contacts(g_session, poseContacts);
    const double poseTime = static_cast<double>(g_skate.pose.tick) + poseContacts[2];
    RelaxRidingPose(ped, h, m, poseTime);
    PreparePopPose(ped, h, m);
    CurlSkateGrip(ped, h, m);
    SkitchBody(h, m); // skitching: crouched, bent toward the car (before the aim: a gun aims from it)
    AimBody(h, m);
    // GTA's arms: a reload's (eased in over its first 10% and out over its
    // last) or the long-gun carry; before SkitchArm, which keeps its hand on the car.
    float gtaW = carryGta;
    if (g_aim.reload > 0.f) {
        auto ramp = [](float a, float b, float x) { float t = std::fmin(1.f, std::fmax(0.f, (x - a) / (b - a))); return t * t * (3.f - 2.f * t); };
        float t = g_aim.reload;
        gtaW = std::fmax(gtaW, ramp(0.f, 0.1f, t) * (1.f - ramp(0.9f, 1.f, t)));
    }
    // A throw: GTA's wind-up and throw (UpdateThrow), in his right hand.
    gtaW = std::fmax(gtaW, easeK(g_aim.throwW));
    gtaW = std::fmax(gtaW, minigunW);
    g_aim.noCut = false;
    if (referencePose) {
        ApplyGtaArms(h, m, 1.f, false); // tests: GTA's held pose drawn as it is, for the photos
    } else if (gtaW > 0.f) {
        ApplyGtaSpine(h, m, minigunW, g_aim.gunHand == 1); // the minigun: GTA's whole upper body on his hips (mirrored: on his other hip)
        ApplyGtaArms(h, m, gtaW, g_aim.gunHand == 1);
        g_aim.cutFrame = 0, g_aim.noCut = true; // the stock cut was placed for the aim: GTA's arms hold the gun elsewhere
        if (g_aim.reload <= 0.f) MP5CarryHand(h, m, carryGta); // the M4's front-hand spot is under the MP5's handguard
        if (minigunW > 0.f) MinigunAim(h, m, minigunW * (g_aim.havePoint ? easeK(g_aim.arm) : 0.f)); // the gun turned onto the aim
    }
    SkitchArm(h, m);
    // Where each elbow ended this frame (SolveLimb limits its swing next frame).
    for (int k = 0; k < 2; k++) {
        int s = RpHAnimIDGetIndex(h, k ? 32 : 22), e = RpHAnimIDGetIndex(h, k ? 33 : 23), w = RpHAnimIDGetIndex(h, k ? 34 : 24);
        if (s < 0 || e < 0 || w < 0) continue;
        CVector S(m[s].pos.x, m[s].pos.y, m[s].pos.z), E(m[e].pos.x, m[e].pos.y, m[e].pos.z), W(m[w].pos.x, m[w].pos.y, m[w].pos.z);
        CVector line = Normalised(W - S, CVector(0.f, 0.f, -1.f));
        CVector way = (E - S) - line * Dot(E - S, line);
        if (way.Magnitude() > 1e-3f) g_elbowWay[k] = Normalised(way, way), g_haveElbowWay[k] = true;
        g_drawnHand[k] = W;
    }
    g_perf.Time(Perf::Hom, [&] { HomTrack(h, m); }); // Hall of Meat: bones hit in a bail
    g_perf.Time(Perf::Gun, [&] { DrawHeldGun(ped, h, m); });
    ApplyFootContacts(m, poseTime, poseContacts);
    CacheNativeShadowPose(ped,h,m); // measured shoe soles, native IK support only
    ReplayRecord(ped, h, m); // replays: this tick as drawn
}

// --------------------------------------------------------------- the board

// The Skate skateboard (deck, trucks, wheels) from skate_ffi, posed with the
// skater's board bones and drawn just before CJ renders, lit by the time of
// day like the world's objects. It is drawn with Direct3D directly between a
// saved and a restored copy of the whole device state: other mods change
// the device behind RenderWare's back, so RenderWare's state cache can't be
// trusted to draw it opaque and depth-tested (it came out see-through).
struct BoardVertex {
    float x, y, z;
    D3DCOLOR colour;
    float u, v;
};
constexpr DWORD kBoardFvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1;

struct BoardPart {
    IDirect3DTexture9* texture = nullptr; // managed: survives device resets
    uint32_t first = 0, count = 0;        // its vertices in sk_board_pose's output
    std::vector<uint16_t> indices;
    std::vector<float> uvs;
};

struct Board {
    bool tried = false; // set up on the first draw
    bool failedLogged = false;
    unsigned posedFrame = ~0u; // reuse the sole solver's board skinning this frame
    std::vector<BoardPart> parts;
    std::vector<float> pivots; // bind-mesh axle/joint centres for replays
    std::vector<float> posed; // 6 floats per vertex
    std::vector<BoardVertex> vertices;
} g_board;

static std::vector<CVector> g_nativeBoardShadowVertices;
static CPed* g_nativeBoardShadowPed=nullptr;
static unsigned g_nativeBoardShadowFrame=~0u;
static CVector g_nativeBoardShadowPosition(0.f,0.f,0.f);

static void CacheNativeBoardShadowPose() {
    if(!g_skate.active ||
        !g_skate.ped ||
        g_replay.active ||
        g_board.posed.empty() ||
        g_board.posed.size()%6!=0)
        return;

    g_nativeBoardShadowVertices.clear();

    g_nativeBoardShadowVertices.reserve(
        g_board.posed.size()/6
    );

    for(size_t i=0;i+5<g_board.posed.size();i+=6) {
        g_nativeBoardShadowVertices.push_back(
            CVector(
                g_board.posed[i],
                g_board.posed[i+1],
                g_board.posed[i+2]
            )
        );
    }

    g_nativeBoardShadowPed=g_skate.ped;
    g_nativeBoardShadowFrame=CTimer::m_FrameCounter;
    g_nativeBoardShadowPosition=
        g_skate.ped->GetPosition();
}

// A mipmapped texture from RGBA rows. Opaque: the converted textures' alpha
// holds other material data.
IDirect3DTexture9* RgbaTexture(IDirect3DDevice9* device, uint32_t width, uint32_t height, const uint8_t* rgba) {
    IDirect3DTexture9* texture = nullptr;
    if (FAILED(device->CreateTexture(width, height, 0, D3DUSAGE_AUTOGENMIPMAP, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
                                     &texture, nullptr))) {
        return nullptr;
    }
    D3DLOCKED_RECT locked{};
    if (FAILED(texture->LockRect(0, &locked, nullptr, 0))) {
        texture->Release();
        return nullptr;
    }
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t* src = rgba + static_cast<size_t>(y) * width * 4;
        auto* dst = static_cast<uint8_t*>(locked.pBits) + static_cast<size_t>(y) * locked.Pitch;
        for (uint32_t x = 0; x < width; x++, src += 4, dst += 4) {
            dst[0] = src[2]; // BGRA in memory
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = 255;
        }
    }
    texture->UnlockRect(0);
    texture->GenerateMipSubLevels();
    return texture;
}

void SetupBoard() {
    g_board.tried = true;
    auto* device = static_cast<IDirect3DDevice9*>(GetD3DDevice());
    if (!device) return;
    SkBoardSurface s[8];
    int n = g_api.board_mesh(g_session, s, 8);
    if (n <= 0 || n > 8) {
        Log("Board: nothing to draw (%s)", n < 0 ? g_api.last_error() : "no surfaces");
        return;
    }
    uint32_t total = 0;
    for (int i = 0; i < n; i++) {
        BoardPart part;
        part.texture = RgbaTexture(device, s[i].width, s[i].height, s[i].rgba);
        if (!part.texture) Log("Board: texture %d (%ux%u) could not be made; that part is drawn plain", i, s[i].width, s[i].height);
        part.first = s[i].first_vertex;
        part.count = s[i].vertex_count;
        part.indices.assign(s[i].indices, s[i].indices + s[i].index_count);
        part.uvs.assign(s[i].uvs, s[i].uvs + static_cast<size_t>(s[i].vertex_count) * 2);
        total = std::max(total, part.first + part.count);
        g_board.parts.push_back(std::move(part));
    }
    int joints = g_api.board_pivots(g_session, nullptr, 0);
    if (joints <= 0 || joints > kReplayJoints) { Log("Board: invalid replay pivot count"); return; }
    g_board.pivots.resize(static_cast<size_t>(joints)*3);
    if(g_api.board_pivots(g_session,g_board.pivots.data(),joints)!=joints) { g_board.pivots.clear(); return; }
    g_board.posed.resize(static_cast<size_t>(total) * 6);
    g_board.vertices.resize(total);
    Log("Board: %d parts, %u vertices", n, total);
}

void SetBoardStates(IDirect3DDevice9* device);
IDirect3DStateBlock9* BoardStates(IDirect3DDevice9* device);

bool BoardReady() {
    return g_board.tried && !g_board.parts.empty();
}

#include "foot_plant.h"

// A replay's board: its recorded joints, blended between ticks (false: none recorded).
bool ReplayBoard(uint32_t total) {
    const ReplayFrame *a, *b;
    float w;
    if (!ReplayFramesAt(ReplayTick(), a, b, w) || !a->joints || a->joints != b->joints) return false;
    if(g_board.pivots.size()!=static_cast<size_t>(a->joints)*3)return false;
    static float joints[kReplayJoints * 16];
    for (int j = 0; j < a->joints; j++) {
        float c[12];
        skate_render::ReplayPivot12(a->joint[j], b->joint[j], &g_board.pivots[j*3], w, c);
        for (int k = 0; k < 4; k++) {
            for (int e = 0; e < 3; e++) joints[j * 16 + k * 4 + e] = c[k * 3 + e];
            joints[j * 16 + k * 4 + 3] = k == 3 ? 1.f : 0.f;
        }
    }
    return g_api.board_pose_joints(g_session, joints, a->joints, g_board.posed.data(), total) == static_cast<int>(total);
}

static void ClearReplayNativeBoardPose() {
    g_nativeBoardShadowPed=nullptr;
    g_nativeBoardShadowVertices.clear();
    g_nativeBoardShadowFrame=~0u;
}

static bool PrepareReplayNativeBoardPose(CPed* ped) {
    ClearReplayNativeBoardPose();

    if(!ped ||
        !g_replay.active ||
        !BoardReady())
        return false;

    const auto total=
        static_cast<uint32_t>(
            g_board.vertices.size()
        );

    if(total==0 ||
        g_board.posed.size()!=
        static_cast<size_t>(total)*6)
        return false;

    // Never fall back to the live skating engine.
    if(!ReplayBoard(total))
        return false;

    g_nativeBoardShadowVertices.reserve(total);

    for(size_t i=0;i<total;++i) {
        const size_t offset=i*6;

        const CVector point(
            g_board.posed[offset],
            g_board.posed[offset+1],
            g_board.posed[offset+2]
        );

        if(!std::isfinite(point.x) ||
            !std::isfinite(point.y) ||
            !std::isfinite(point.z)) {

            ClearReplayNativeBoardPose();

            return false;
        }

        g_nativeBoardShadowVertices.push_back(point);
    }

    g_nativeBoardShadowPed=ped;

    g_nativeBoardShadowPosition=
        ped->GetPosition();

    g_nativeBoardShadowFrame=
        CTimer::m_FrameCounter;

    return true;
}

void DrawBoard() {
    if (!g_board.tried) SetupBoard();
    if (g_board.parts.empty()) return;
    auto total = static_cast<uint32_t>(g_board.vertices.size());
    if (g_replay.active ? !ReplayBoard(total) && g_api.board_pose(g_session, g_board.posed.data(), total) != static_cast<int>(total)
                        : g_board.posedFrame != CTimer::m_FrameCounter && g_api.board_pose(g_session, g_board.posed.data(), total) != static_cast<int>(total)) {
        if (!g_board.failedLogged) Log("sk_board_pose failed: %s", g_api.last_error());
        g_board.failedLogged = true;
        return;
    }
    CacheNativeBoardShadowPose();

    // Lit by the lights the game set up for CJ this frame (CEntity::
    // SetupLighting runs just before CPed::Render): the time of day's
    // ambient and sun, scaled by the shade he stands in, so the board matches
    // him at every hour. 1.0 US addresses, from gta-reversed's app_light.h.
    const auto& ambientLight = *reinterpret_cast<const RwRGBAReal*>(0xC886A4); // AmbientLightColour
    const auto& directLight = *reinterpret_cast<const RwRGBAReal*>(0xC88694);  // DirectionalLightColour
    RpLight* directional = *reinterpret_cast<RpLight**>(0xC886EC);             // pDirect
    // CJ's own materials and shaders take less of those lights than the raw
    // values; BoardBrightness matches the board to him (test runs may
    // override it with the SK_BOARD_BRIGHTNESS environment variable).
    float brightness = g_cfg.boardBrightness;
    char env[32];
    if (GetEnvironmentVariableA("SK_BOARD_BRIGHTNESS", env, sizeof env)) brightness = std::strtof(env, nullptr);
    const float ambient[3] = {ambientLight.red * brightness, ambientLight.green * brightness, ambientLight.blue * brightness};
    const float direct[3] = {directLight.red * brightness, directLight.green * brightness, directLight.blue * brightness};
    CVector toLight(0.f, 0.f, 0.f); // none while the game has the directional light off (interiors)
    if (directional && (RpLightGetFlags(directional) & rpLIGHTLIGHTATOMICS)) {
        const RwV3d& at = RwFrameGetLTM(RpLightGetFrame(directional))->at; // the way the light shines
        toLight = CVector(-at.x, -at.y, -at.z);
    }
    for (size_t i = 0; i < g_board.parts.size(); ++i) {
        const BoardPart& part = g_board.parts[i];
        // The converted retail board exports deck, truck, then wheel material.
        int color = g_board.parts.size() == 3 && i == 0 ? g_kit.choice[DeckColor]
                  : g_board.parts.size() == 3 && i == 2 ? g_kit.choice[WheelColor] : 0;
        const BoardColor& tint = kBoardColors[color];
        const float rgb[] = {tint.red, tint.green, tint.blue};
        for (uint32_t k = 0; k < part.count; k++) {
            const float* p = &g_board.posed[static_cast<size_t>(part.first + k) * 6];
            float facing = std::fmax(0.f, p[3] * toLight.x + p[4] * toLight.y + p[5] * toLight.z);
            auto channel = [&](int i) {
                return static_cast<DWORD>(std::fmin(1.f, ambient[i] + direct[i] * facing) * rgb[i] * 255.f);
            };
            g_board.vertices[part.first + k] = {p[0], p[1], p[2], D3DCOLOR_XRGB(channel(0), channel(1), channel(2)),
                                                part.uvs[k * 2], part.uvs[k * 2 + 1]};
        }
    }
    auto* device = static_cast<IDirect3DDevice9*>(GetD3DDevice());
    IDirect3DStateBlock9* saved = device ? BoardStates(device) : nullptr;
    if (!saved || FAILED(saved->Capture())) return; // what RenderWare had, put back after
    SetBoardStates(device);
    for (const BoardPart& part : g_board.parts) {
        device->SetTexture(0, part.texture);
        device->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, part.count, static_cast<UINT>(part.indices.size() / 3),
                                       part.indices.data(), D3DFMT_INDEX16, &g_board.vertices[part.first], sizeof(BoardVertex));
    }
    saved->Apply();
}

#include "skater_shadows.h"

struct NativeBoardCasterCache {
    RpGeometry* geometry=nullptr;
    RpAtomic* atomic=nullptr;
    RwFrame* frame=nullptr;

    size_t vertexCount=0;
    std::vector<uint16_t> topology;

    unsigned builds=0;
};

static NativeBoardCasterCache g_nativeBoardCaster;

static void ReleaseNativeBoardCaster() {
    auto& c=g_nativeBoardCaster;

    if(c.atomic)RpAtomicDestroy(c.atomic);
    if(c.frame)RwFrameDestroy(c.frame);
    if(c.geometry)RpGeometryDestroy(c.geometry);

    c.atomic=nullptr;
    c.frame=nullptr;
    c.geometry=nullptr;
    c.vertexCount=0;
    c.topology.clear();
}

static bool CaptureBoardWithNativeClump(
    CPed* ped,
    CRealTimeShadow* shadow,
    RwTexture*& texture
) {
    static DWORD lastFailure=0;

    auto fail=[&](int stage) {
        const DWORD now=GetTickCount();

        if(now-lastFailure>=2000) {
            lastFailure=now;

            Log(
                "NativeBoardCacheFailed stage=%d",
                stage
            );
        }

        return false;
    };

    if(!ped ||
        !shadow ||
        shadow->m_pOwner!=ped ||
        shadow->m_nRwObjectType!=2 ||
        !ped->m_pRwClump ||
        g_nativeBoardShadowPed!=ped ||
        g_nativeBoardShadowVertices.empty())
        return fail(1);

    const unsigned age=
        CTimer::m_FrameCounter-g_nativeBoardShadowFrame;

    if(age>3)return fail(2);

    const size_t count=
        g_nativeBoardShadowVertices.size();

    if(count>65535)return fail(3);

    const CVector position=ped->GetPosition();

    const float shift=
        (position-g_nativeBoardShadowPosition).Magnitude();

    if(!std::isfinite(shift) || shift>4.f)
        return fail(4);

    LARGE_INTEGER prepareStart{},prepareEnd{};

    QueryPerformanceCounter(&prepareStart);

    // Reuse the CPU index buffer as well.
    static std::vector<uint16_t> indices;

    indices.clear();

    for(const auto& part:g_board.parts) {
        if(part.indices.size()%3!=0)
            return fail(5);

        for(auto index:part.indices) {
            const size_t v=
                static_cast<size_t>(part.first)+index;

            if(index>=part.count || v>=count)
                return fail(6);

            indices.push_back(
                static_cast<uint16_t>(v)
            );
        }
    }

    if(indices.empty())return fail(7);

    auto& c=g_nativeBoardCaster;

    const bool rebuild=
        !c.geometry ||
        !c.atomic ||
        !c.frame ||
        c.vertexCount!=count ||
        c.topology!=indices;

    if(rebuild) {
        ReleaseNativeBoardCaster();

        c.geometry=RpGeometryCreate(
            static_cast<RwInt32>(count),
            static_cast<RwInt32>(indices.size()/3),
            rpGEOMETRYPOSITIONS
        );

        if(!c.geometry)return fail(8);

        RpMaterial* material=RpMaterialCreate();

        if(!material) {
            ReleaseNativeBoardCaster();
            return fail(9);
        }

        auto* triangles=
            RpGeometryGetTriangles(c.geometry);

        for(size_t i=0;i<indices.size()/3;++i) {
            auto& triangle=triangles[i];

            triangle.vertIndex[0]=indices[i*3];
            triangle.vertIndex[1]=indices[i*3+1];
            triangle.vertIndex[2]=indices[i*3+2];

            RpGeometryTriangleSetMaterial(
                c.geometry,&triangle,material
            );
        }

        RpMaterialDestroy(material);

        c.atomic=RpAtomicCreate();
        c.frame=RwFrameCreate();

        if(!c.atomic || !c.frame) {
            ReleaseNativeBoardCaster();
            return fail(10);
        }

        c.vertexCount=count;
        c.topology=indices;
    } else {
        // Only the animated positions need updating.
        if(!RpGeometryLock(
            c.geometry,rpGEOMETRYLOCKVERTICES
        )) {
            ReleaseNativeBoardCaster();
            return fail(11);
        }
    }

    auto* morph=
        RpGeometryGetMorphTarget(c.geometry,0);

    if(!morph) {
        ReleaseNativeBoardCaster();
        return fail(12);
    }

    auto* vertices=RpMorphTargetGetVertices(morph);

    if(!vertices) {
        ReleaseNativeBoardCaster();
        return fail(13);
    }

    CVector center(0.f,0.f,0.f);

    for(size_t i=0;i<count;++i) {
        const CVector local=
            g_nativeBoardShadowVertices[i]-
            g_nativeBoardShadowPosition;

        vertices[i]={local.x,local.y,local.z};

        center+=local;
    }

    center=center*(1.f/static_cast<float>(count));

    float radius=0.f;

    for(size_t i=0;i<count;++i) {
        const CVector p(
            vertices[i].x,
            vertices[i].y,
            vertices[i].z
        );

        radius=std::max(
            radius,(p-center).Magnitude()
        );
    }

    RwSphere sphere{};
    sphere.center={center.x,center.y,center.z};
    sphere.radius=radius+0.01f;

    RpMorphTargetSetBoundingSphere(morph,&sphere);

    if(!RpGeometryUnlock(c.geometry)) {
        ReleaseNativeBoardCaster();
        return fail(14);
    }

    if(rebuild) {
        RpAtomicSetFrame(c.atomic,c.frame);
        ++c.builds;
    }

    RpAtomicSetGeometry(c.atomic,c.geometry,0);

    RwV3d translation={
        position.x,position.y,position.z
    };

    RwFrameTranslate(
        c.frame,&translation,rwCOMBINEREPLACE
    );

    RwFrameUpdateObjects(c.frame);

    QueryPerformanceCounter(&prepareEnd);

    // Preserve the proven SilentPatch-compatible capture.
    RpClump* clump=ped->m_pRwClump;

    if(!RpClumpAddAtomic(clump,c.atomic))
        return fail(15);

    texture=shadow->Update();

    RpClumpRemoveAtomic(clump,c.atomic);

    // Keep the detached geometry available for reuse.

    char trace[8]={};
    static unsigned lastReport=~0u;

    if(GetEnvironmentVariableA(
        "SK_SHADOW_TRACE",trace,sizeof trace
    ) && trace[0]=='1' &&
        (lastReport==~0u ||
         CTimer::m_FrameCounter-lastReport>=120u))
    {
        lastReport=CTimer::m_FrameCounter;

        LARGE_INTEGER frequency{};

        QueryPerformanceFrequency(&frequency);

        const double prepareMs=
            frequency.QuadPart>0
            ? 1000.0*
              static_cast<double>(
                  prepareEnd.QuadPart-
                  prepareStart.QuadPart
              )/
              static_cast<double>(frequency.QuadPart)
            : 0.0;

        Log(
            "NativeBoardCache attached=1 builds=%u rebuilt=%d vertices=%zu triangles=%zu prepareMs=%.3f",
            c.builds,
            rebuild?1:0,
            count,
            indices.size()/3,
            prepareMs
        );
    }

    return true;
}
static void SubmitNativeBoardShadow(
    CPed* ped,CRealTimeShadow* shadow
) {
    if(!ped || !shadow ||
        !shadow->m_pLight ||
        g_nativeBoardShadowPed!=ped ||
        g_nativeBoardShadowVertices.empty() ||
        g_replay.active ||
        ped->m_nAreaCode!=0)
        return;

    const unsigned age=
        CTimer::m_FrameCounter-g_nativeBoardShadowFrame;

    if(age>3)return;

    static unsigned submittedFrame=~0u;

    if(submittedFrame==CTimer::m_FrameCounter)
        return;

    auto* lightFrame=RpLightGetFrame(shadow->m_pLight);

    if(!lightFrame)return;

    const auto* lightMatrix=RwFrameGetLTM(lightFrame);

    if(!lightMatrix)return;

    // Native shadow-light direction.

    CVector direction(
        -lightMatrix->at.x,
        -lightMatrix->at.y,
        -lightMatrix->at.z
    );

    if(direction.z<0.f)
        direction=direction*(-1.f);

    direction=Normalised(
        direction,CVector(0.f,0.f,1.f)
    );

    // Prevent extreme horizon stretching.

    const float hour =
        static_cast<float>(CClock::ms_nGameClockHours) +
        static_cast<float>(CClock::ms_nGameClockMinutes)/60.f;

    auto smoothDay=[](float x) {
        x=std::clamp(x,0.f,1.f);
        return x*x*(3.f-2.f*x);
    };

    const float daylight =
        smoothDay((hour-5.5f)/1.5f) *
        smoothDay((19.5f-hour)/1.5f);

    const float minimumZ =
        0.20f*daylight + 0.55f*(1.f-daylight);

    if(direction.z < minimumZ) {
        const float horizontal =
            std::sqrt(
                direction.x*direction.x +
                direction.y*direction.y
            );

        if(horizontal>0.0001f) {
            const float scale =
                std::sqrt(1.f-minimumZ*minimumZ) /
                horizontal;

            direction.x *= scale;
            direction.y *= scale;
            direction.z = minimumZ;
        }
    }

    direction=Normalised(
        direction,CVector(0.f,0.f,1.f)
    );

    const CVector shift=
        ped->GetPosition()-g_nativeBoardShadowPosition;

    const float distance=shift.Magnitude();

    if(!std::isfinite(distance) || distance>4.f)
        return;

    const int strength=std::clamp(
        static_cast<int>(
            shadow->m_nIntensity *
            (0.65f*daylight + 0.22f*(1.f-daylight))
        ),
        0,75
    );

    if(strength<=0)return;

    auto& board=g_boardShadow;

    board.points.clear();
    board.triangles.clear();

    for(const auto& p:g_nativeBoardShadowVertices)
        board.points.push_back(p+shift);

    for(const auto& part:g_board.parts) {
        for(auto idx:part.indices) {
            const size_t vertex=
                static_cast<size_t>(part.first)+idx;

            if(idx>=part.count ||
                vertex>=board.points.size())
                return;

            board.triangles.push_back(
                static_cast<uint32_t>(vertex)
            );
        }
    }

    submittedFrame=CTimer::m_FrameCounter;

    const bool rendered=RenderSoftCaster(
        board,direction,strength
    );

    static unsigned lastBoardReport=~0u;

    char trace[8]={};

    if(GetEnvironmentVariableA(
        "SK_SHADOW_TRACE",trace,sizeof trace
    ) && trace[0]=='1' &&
        (lastBoardReport==~0u ||
         CTimer::m_FrameCounter-lastBoardReport>=120u))
    {
        lastBoardReport=CTimer::m_FrameCounter;

        Log(
            "NativeBoardShadow rendered=%d age=%u vertices=%zu strength=%d direction=(%.3f,%.3f,%.3f)",
            rendered?1:0,
            age,
            board.points.size(),
            strength,
            direction.x,
            direction.y,
            direction.z
        );
    }
}

// The device states DrawBoard sets.
void SetBoardStates(IDirect3DDevice9* device) {
    // Positions are already in the world; the camera's view and projection
    // are the ones RenderWare set for the frame.
    const D3DMATRIX identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    device->SetTransform(D3DTS_WORLD, &identity);
    device->SetVertexShader(nullptr);
    device->SetPixelShader(nullptr);
    device->SetFVF(kBoardFvf);
    device->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    device->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetRenderState(D3DRS_LIGHTING, FALSE);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    device->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
    device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
}

// A state block holding just those states (and the texture, stream and
// indices the board's draws change), made once: each frame it captures
// RenderWare's values and puts them back. (A new D3DSBT_ALL block every
// frame cost ~0.1 ms.) Released when the device is lost, as D3D9 requires
// before a reset; made again after.
IDirect3DStateBlock9* g_boardStates = nullptr;

IDirect3DStateBlock9* BoardStates(IDirect3DDevice9* device) {
    if (g_boardStates) return g_boardStates;
    if (FAILED(device->BeginStateBlock())) return nullptr;
    SetBoardStates(device);
    device->SetTexture(0, nullptr);
    device->SetStreamSource(0, nullptr, 0, 0);
    device->SetIndices(nullptr);
    if (FAILED(device->EndStateBlock(&g_boardStates))) g_boardStates = nullptr;
    return g_boardStates;
}

void ReleaseBoardStates() {
    if (g_boardStates) g_boardStates->Release();
    g_boardStates = nullptr;
}

// ------------------------------------------------------- skateboard sounds

// Skate 3's own skateboard sounds, made by Setup from the player's game
// (skate-audio\sfx): the wheels rolling on whatever CJ rides (concrete,
// street, brick, grass, wood, metal), pops, flips, landings, grinds and bails,
// driven each frame by the skater's state (sk_feedback). They play through
// XAudio2 (sound.h) at the game's SFX volume.
Sound g_sound;
bool g_windowPaused = false; // the game window lost focus (the game pauses its own audio)
bool g_logSounds = false;    // log each moment's sound (test runs)

enum Ground { kConcrete, kAsphalt, kBrick, kGrass, kWood, kMetal, kGrounds };
const char* const kGroundNames[kGrounds] = {"concrete", "street", "brick", "grass", "wood", "metal"};
// How loud each ground's rolling loop is, against the others.
constexpr float kRollGain[kGrounds] = {0.55f, 0.6f, 0.6f, 0.45f, 0.6f, 0.5f};

struct SkateSounds {
    bool ready = false;
    std::vector<int> pop, flip, flipFast, land, seam, bail, body, board; // clips
    std::vector<int> pushShoe;
    uint32_t pushContacts[2] = {};
    bool havePush = false;
    int roll[kGrounds][2];         // loops per ground: rolling fast, slow (-1: none)
    float rollVolume[kGrounds][2] = {};
    std::vector<int> grinds[2];    // loops: concrete, metal
    int grind = -1;                // the grind loop in use
    float grindVolume = 0.f;
    int slide = -1, air = -1;      // loops: the body sliding in a bail, the wheels spinning in the air
    int combo[2] = {-1, -1};       // Skate 3's combo sounds as the multiplier steps up: x2, x3
    // Feel: loops that follow speed (wind, rattle, tone, cloth flapping),
    // powerslides and the foot brake; one-shots for cars whooshing by, the
    // swell before a big landing, cloth on tricks, the rattle after a pop,
    // truck squeaks on hard carves, the loose board tumbling after a bail.
    enum FeelLoop { kWind, kRattle, kTone, kFlap, kSlideSkid, kBrake, kFeelLoops };
    int feel[kFeelLoops] = {-1, -1, -1, -1, -1, -1};
    float feelVolume[kFeelLoops] = {};
    std::vector<int> whoosh, preland, cloth, rattle, squeak, tumble;
    struct Passing {
        const void* car;
        float closing; // last frame's closing speed (m/s, >0 coming nearer)
        ULONGLONG whooshedAt;
    };
    std::vector<Passing> passing;  // cars near the skater
    float airTime = 0.f;
    bool prelanded = false;        // the pre-landing swell played this air
    ULONGLONG squeakAt = 0, tumbleAt = 0, airProbeAt = 0;
    float groundBelow = 0.f;       // the ground under the board in the air (z, metres)
    bool groundKnown = false;
    CVector boardVelocity;
    float slideVolume = 0.f, airVolume = 0.f, airStart = 0.f;
    SkFeedback last{};
    bool haveLast = false;
    Ground ground = kConcrete;
    bool metal = false;            // the board is on metal (rails): grinds sound like it
    ULONGLONG probeAt = 0;
    float seamTravel = 0.f, seamEvery = 1.f;
    bool flipped = false;          // a flip sound already played this air
    CVector riderVelocity;
    ULONGLONG bodyHitAt = 0, boardAt = 0;
    std::mt19937 rng{1234567u};
    std::vector<std::string> texturesSeen; // logged once each, for tuning the word lists
} g_sfx;

std::vector<int> LoadClips(const std::wstring& dir, const std::wstring& prefix) {
    std::vector<int> clips;
    for (int i = 1; i <= 16; i++) {
        int clip = g_sound.Load(dir + L"\\" + prefix + L"_" + std::to_wstring(i) + L".wav");
        if (clip < 0) break;
        clips.push_back(clip);
    }
    return clips;
}

int LoadLoop(const std::wstring& dir, const std::wstring& name) {
    return g_sound.AddLoop(g_sound.Load(dir + L"\\" + name + L".wav"));
}

void LoadSounds() {
    std::wstring dir = g_cfg.audioDir + L"\\sfx";
    SkateSounds& s = g_sfx;
    s.pop = LoadClips(dir, L"pop");
    s.flip = LoadClips(dir, L"flip");
    s.flipFast = LoadClips(dir, L"flipfast");
    s.land = LoadClips(dir, L"land");
    s.seam = LoadClips(dir, L"seam");
    s.bail = LoadClips(dir, L"bail");
    s.body = LoadClips(dir, L"body");
    s.board = LoadClips(dir, L"board");
    s.pushShoe = LoadClips(dir, L"push_shoe");
    Log("Sounds: %zu native skate-shoe push clips",s.pushShoe.size());
    static const wchar_t* const rolls[kGrounds] = {L"roll_concrete", L"roll_asphalt", L"roll_brick", L"roll_grass", L"roll_wood", L"roll_metal"};
    int loops = 0;
    for (int g = 0; g < kGrounds; g++) {
        s.roll[g][0] = LoadLoop(dir, rolls[g]);
        s.roll[g][1] = LoadLoop(dir, std::wstring(rolls[g]) + L"_slow");
        loops += (s.roll[g][0] >= 0) + (s.roll[g][1] >= 0);
    }
    for (int i = 1; i <= 8; i++) {
        int concrete = LoadLoop(dir, L"grind_concrete_" + std::to_wstring(i)), steel = LoadLoop(dir, L"grind_metal_" + std::to_wstring(i));
        if (concrete >= 0) s.grinds[0].push_back(concrete);
        if (steel >= 0) s.grinds[1].push_back(steel);
    }
    s.slide = LoadLoop(dir, L"bodyslide");
    s.air = LoadLoop(dir, L"wheels_air");
    s.combo[0] = g_sound.Load(dir + L"\\combo_x2.wav");
    s.combo[1] = g_sound.Load(dir + L"\\combo_x3.wav");
    if (s.combo[0] < 0) Log("Sounds: no combo sounds (run Setup again to convert them)");
    static const wchar_t* const feelLoops[SkateSounds::kFeelLoops] = {L"speed_wind", L"speed_rattle", L"speed_tone", L"cloth_flap",
                                                                      L"powerslide", L"footbrake"};
    int feel = 0;
    for (int i = 0; i < SkateSounds::kFeelLoops; i++) feel += (s.feel[i] = LoadLoop(dir, feelLoops[i])) >= 0;
    s.whoosh = LoadClips(dir, L"whoosh");
    s.preland = LoadClips(dir, L"preland");
    s.cloth = LoadClips(dir, L"cloth");
    s.rattle = LoadClips(dir, L"rattle");
    s.squeak = LoadClips(dir, L"squeak");
    s.tumble = LoadClips(dir, L"tumble");
    Log("Sounds: %d feel loops, %zu whooshes, %zu cloth, %zu squeaks, %zu tumbles%s", feel, s.whoosh.size(), s.cloth.size(),
        s.squeak.size(), s.tumble.size(), feel ? "" : " (run Setup again to convert them)");
    s.ready = loops > 0 || !s.pop.empty();
    Log("Sounds: %d rolling loops, %zu pops, %zu flips, %zu landings, %zu+%zu grinds, %zu bails (%s)", loops, s.pop.size(),
        s.flip.size() + s.flipFast.size(), s.land.size(), s.grinds[0].size(), s.grinds[1].size(), s.bail.size() + s.body.size(),
        s.ready ? "ready" : "none found: run Setup again to convert Skate 3's audio");
}

int PickClip(const std::vector<int>& clips) {
    return clips.empty() ? -1 : clips[g_sfx.rng() % clips.size()];
}

// Skate 3's combo sound as a landing steps the multiplier up to x2 or x3
// (x1.5 is silent in Skate 3).
void PlayComboSound(float multiplier) {
    const SkateSounds& s = g_sfx;
    if (multiplier < 1.99f) return;
    if (multiplier >= 2.99f && s.combo[1] >= 0) g_sound.Play(s.combo[1], 1.1f); // user: x3 +10%
    else g_sound.Play(s.combo[0], 0.85f * 1.05f);                               // user: x2 +5%
    if (g_logSounds) Log("Sound: combo x%.1f", multiplier);
}

float Ramp(float v, float from, float to) {
    float t = std::fmin(std::fmax((v - from) / (to - from), 0.f), 1.f);
    return t * t * (3.f - 2.f * t);
}

// Moves `v` toward `target` at `rate` per second (of the gap).
void Approach(float& v, float target, float dt, float rate) {
    v += (target - v) * std::fmin(1.f, dt * rate);
    if (std::fabs(v - target) < 0.002f) v = target;
}

// The ground under the board. San Andreas' collision surfaces have no brick,
// and paving, plazas and many roads are plain "pavement" or "default", so the
// texture drawn there decides first (the name of the render triangle under
// the board), and the collision surface only when no word in it fits.
Ground GroundFromSurface(int surface) {
    switch (surface) {
    case SURFACE_TARMAC:
    case SURFACE_TARMAC_FUCKED:
    case SURFACE_TARMAC_REALLYFUCKED:
        return kAsphalt;
    case SURFACE_GRASS_SHORT_LUSH: case SURFACE_GRASS_MEDIUM_LUSH: case SURFACE_GRASS_LONG_LUSH: case SURFACE_GRASS_SHORT_DRY:
    case SURFACE_GRASS_MEDIUM_DRY: case SURFACE_GRASS_LONG_DRY: case SURFACE_GOLFGRASS_ROUGH: case SURFACE_GOLFGRASS_SMOOTH:
    case SURFACE_STEEP_SLIDYGRASS: case SURFACE_FLOWERBED: case SURFACE_MEADOW: case SURFACE_WASTEGROUND: case SURFACE_WOODLANDGROUND:
    case SURFACE_VEGETATION: case SURFACE_MUD_WET: case SURFACE_MUD_DRY: case SURFACE_DIRT: case SURFACE_DIRTTRACK: case SURFACE_GRAVEL:
    case SURFACE_SAND_DEEP: case SURFACE_SAND_MEDIUM: case SURFACE_SAND_COMPACT: case SURFACE_SAND_ARID: case SURFACE_SAND_MORE:
    case SURFACE_SAND_BEACH: case SURFACE_HEDGE: case SURFACE_PARKGRASS:
        return kGrass;
    case SURFACE_WOOD_CRATES: case SURFACE_WOOD_SOLID: case SURFACE_WOOD_THIN: case SURFACE_WOOD_BENCH: case SURFACE_FLOORBOARD:
    case SURFACE_STAIRSWOOD: case SURFACE_WOOD_PICKET_FENCE: case SURFACE_WOOD_SLATTED_FENCE: case SURFACE_WOOD_RANCH_FENCE:
        return kWood;
    case SURFACE_GARAGE_DOOR: case SURFACE_THICK_METAL_PLATE: case SURFACE_SCAFFOLD_POLE: case SURFACE_LAMP_POST:
    case SURFACE_METAL_GATE: case SURFACE_METAL_CHAIN_FENCE: case SURFACE_GIRDER: case SURFACE_SURFACE_FIRE_HYDRANT: case SURFACE_CONTAINER:
    case SURFACE_NEWS_VENDOR: case SURFACE_CAR: case SURFACE_CAR_PANEL: case SURFACE_CAR_MOVINGCOMPONENT: case SURFACE_STAIRSMETAL:
    case SURFACE_FLOORMETAL: case SURFACE_THIN_METAL_SHEET: case SURFACE_METAL_BARREL: case SURFACE_METAL_DUMPSTER: case SURFACE_RAILTRACK:
        return kMetal;
    default:
        if (surface >= SURFACE_P_SAND && surface <= SURFACE_P_SANDBEACH) return kGrass;
        if (surface >= SURFACE_P_GRASS_SHORT && surface <= SURFACE_P_WOODDENSE) return kGrass;
        if (surface >= SURFACE_P_MOUNTAIN && surface <= SURFACE_P_SPARSEFLOWERS) return kGrass;
        if (surface >= SURFACE_P_GRASSLIGHT && surface <= SURFACE_P_GRASSDIRTMIX) return kGrass;
        return kConcrete;
    }
}

// Words in San Andreas' texture names, first match wins.
bool GroundFromTexture(std::string name, Ground& out) {
    for (char& c : name) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    static const struct {
        const char* word;
        Ground ground;
    } kWords[] = {
        {"brick", kBrick}, {"cobble", kBrick}, {"paving", kBrick}, {"paver", kBrick}, {"tile", kBrick}, {"flagstone", kBrick},
        {"grass", kGrass}, {"grss", kGrass}, {"lawn", kGrass}, {"turf", kGrass}, {"weed", kGrass}, {"dirt", kGrass},
        {"mud", kGrass}, {"sand", kGrass}, {"gravel", kGrass}, {"soil", kGrass}, {"field", kGrass},
        {"sidewalk", kConcrete}, {"pavement", kConcrete}, {"kerb", kConcrete}, {"curb", kConcrete}, {"conc", kConcrete},
        {"cement", kConcrete}, {"plaza", kConcrete}, {"slab", kConcrete},
        {"road", kAsphalt}, {"tar_", kAsphalt}, {"tarmac", kAsphalt}, {"asphalt", kAsphalt}, {"street", kAsphalt},
        {"freew", kAsphalt}, {"hiway", kAsphalt}, {"highway", kAsphalt}, {"carpark", kAsphalt}, {"junction", kAsphalt},
        {"crossing", kAsphalt}, {"runway", kAsphalt},
        {"wood", kWood}, {"plank", kWood}, {"floorboard", kWood}, {"pier", kWood}, {"boardwalk", kWood},
        {"metal", kMetal}, {"steel", kMetal}, {"grate", kMetal}, {"grill", kMetal}, {"iron", kMetal},
    };
    if (name.rfind("tar", 0) == 0) { // Tar_1line256HV and friends
        out = kAsphalt;
        return true;
    }
    for (const auto& w : kWords) {
        if (name.find(w.word) != std::string::npos) {
            out = w.ground;
            return true;
        }
    }
    return false;
}

// The texture of the triangle of `atomic` under the world point p (at most
// 1.5 m below it), or null.
const char* TextureUnderAtomic(RpAtomic* atomic, const Xform& x, const CVector& p, float& bestDz) {
    RpGeometry* g = atomic ? RpAtomicGetGeometry(atomic) : nullptr;
    if (!g || !g->morphTarget || !g->morphTarget[0].verts) return nullptr;
    const RwV3d* v = g->morphTarget[0].verts;
    CVector d = p - x.pos;
    float lx = Dot(d, x.right), ly = Dot(d, x.fwd), lz = Dot(d, x.up);
    const char* best = nullptr;
    auto test = [&](unsigned ia, unsigned ib, unsigned ic, RpMaterial* material) {
        if (ia >= static_cast<unsigned>(g->numVertices) || ib >= static_cast<unsigned>(g->numVertices) ||
            ic >= static_cast<unsigned>(g->numVertices)) {
            return;
        }
        const RwV3d &a = v[ia], &b = v[ib], &c = v[ic];
        float det = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
        if (std::fabs(det) < 1e-6f) return;
        float wa = ((b.y - c.y) * (lx - c.x) + (c.x - b.x) * (ly - c.y)) / det;
        float wb = ((c.y - a.y) * (lx - c.x) + (a.x - c.x) * (ly - c.y)) / det;
        if (wa < -0.01f || wb < -0.01f || wa + wb > 1.01f) return;
        float z = wa * a.z + wb * b.z + (1.f - wa - wb) * c.z;
        float dz = lz - z;
        if (dz < -0.3f || dz > 1.5f || dz >= bestDz) return;
        if (!material || !material->texture) return;
        bestDz = dz;
        best = material->texture->name;
    };
    if (g->triangles) {
        for (int i = 0; i < g->numTriangles; i++) {
            const RpTriangle& t = g->triangles[i];
            test(t.vertIndex[0], t.vertIndex[1], t.vertIndex[2],
                 t.matIndex < g->matList.numMaterials ? g->matList.materials[t.matIndex] : nullptr);
        }
    } else if (g->mesh) { // only the instanced meshes kept: walk them
        const RpMesh* mesh = reinterpret_cast<const RpMesh*>(g->mesh + 1);
        bool strip = (g->mesh->flags & rpMESHHEADERTRISTRIP) != 0;
        for (int m = 0; m < g->mesh->numMeshes; m++, mesh++) {
            const RxVertexIndex* idx = mesh->indices;
            if (!idx) continue;
            if (strip) {
                for (RwUInt32 i = 2; i < mesh->numIndices; i++) test(idx[i - 2], idx[i - 1], idx[i], mesh->material);
            } else {
                for (RwUInt32 i = 2; i < mesh->numIndices; i += 3) test(idx[i - 2], idx[i - 1], idx[i], mesh->material);
            }
        }
    }
    return best;
}

const char* TextureUnder(CEntity* e, const CVector& p) {
    if (!e || !e->m_pRwObject) return nullptr;
    Xform x = XformOf(e);
    float bestDz = 1e9f;
    if (e->m_pRwObject->type == rpATOMIC) return TextureUnderAtomic(reinterpret_cast<RpAtomic*>(e->m_pRwObject), x, p, bestDz);
    if (e->m_pRwObject->type != rpCLUMP) return nullptr;
    struct Search {
        const Xform* x;
        const CVector* p;
        float* bestDz;
        const char* best;
    } search{&x, &p, &bestDz, nullptr};
    RpClumpForAllAtomics(reinterpret_cast<RpClump*>(e->m_pRwObject), [](RpAtomic* a, void* data) -> RpAtomic* {
        auto* s = static_cast<Search*>(data);
        if (const char* t = TextureUnderAtomic(a, *s->x, *s->p, *s->bestDz)) s->best = t;
        return a;
    }, &search);
    return search.best;
}

void ProbeGround(const CVector& feet) {
    // A dropped object under the board first: its GTA collision is often off
    // (traffic bumps), so the line below wouldn't see it.
    const char* texture = nullptr;
    float bestDz = 1e9f;
    CVector probe(feet.x, feet.y, feet.z + 0.3f);
    g_dropper.ForNear(feet, 1.f, [&](CObject* o, const dropper::Kind&) {
        if (o->m_pRwObject && o->m_pRwObject->type == rpATOMIC) {
            if (const char* t = TextureUnderAtomic(reinterpret_cast<RpAtomic*>(o->m_pRwObject), XformOf(o), probe, bestDz)) texture = t;
        }
    });
    int surface = 0;
    Ground ground = kConcrete;
    if (!texture) {
        CColPoint cp{};
        CEntity* hit = nullptr;
        if (!CWorld::ProcessVerticalLine(CVector(feet.x, feet.y, feet.z + 0.5f), feet.z - 1.5f, cp, hit, true, true, false, true, true,
                                         false, nullptr)) {
            return; // keep the last ground
        }
        surface = cp.m_nSurfaceTypeB;
        ground = GroundFromSurface(surface);
        texture = TextureUnder(hit, probe);
    }
    Ground fromTexture;
    if (texture && GroundFromTexture(texture, fromTexture)) ground = fromTexture;
    g_sfx.ground = ground;
    g_sfx.metal = ground == kMetal;
    std::string name = texture ? texture : "(none)";
    if (g_sfx.texturesSeen.size() < 300 &&
        std::find(g_sfx.texturesSeen.begin(), g_sfx.texturesSeen.end(), name) == g_sfx.texturesSeen.end()) {
        g_sfx.texturesSeen.push_back(name);
        Log("Ground: texture %s, surface %d -> %s", name.c_str(), surface, kGroundNames[ground]);
    }
}

// All loops silent at once (skating stopped).
void SilenceSounds() {
    SkateSounds& s = g_sfx;
    for (int g = 0; g < kGrounds; g++) {
        for (int k = 0; k < 2; k++) {
            s.rollVolume[g][k] = 0.f;
            g_sound.SetLoop(s.roll[g][k], 0.f, 1.f);
        }
    }
    s.grindVolume = s.slideVolume = s.airVolume = 0.f;
    g_sound.SetLoop(s.grind, 0.f, 1.f);
    g_sound.SetLoop(s.slide, 0.f, 1.f);
    g_sound.SetLoop(s.air, 0.f, 1.f);
    for (int i = 0; i < SkateSounds::kFeelLoops; i++) {
        s.feelVolume[i] = 0.f;
        g_sound.SetLoop(s.feel[i], 0.f, 1.f);
    }
    s.passing.clear();
    s.haveLast = false;
    s.havePush = false;
    s.boardAt = 0;
}

// Cars passing close and fast whoosh by: each car's closing speed turning
// from coming nearer to going away is its closest approach.
void WhooshBys(const CVector& feet, const CVector& board) {
    SkateSounds& s = g_sfx;
    if (s.whoosh.empty() || !CPools::ms_pVehiclePool) return;
    ULONGLONG now = GetTickCount64();
    std::vector<SkateSounds::Passing> nearby;
    for (int i = 0; i < CPools::ms_pVehiclePool->m_nSize; i++) {
        CVehicle* car = CPools::ms_pVehiclePool->GetAt(i);
        if (!car) continue;
        CVector p = car->GetPosition() - feet;
        float distance = p.Magnitude();
        if (distance > 15.f || distance < 0.01f) continue;
        CVector v = car->m_vecMoveSpeed * 50.f - board; // relative to the skater, m/s
        float closing = -(p.x * v.x + p.y * v.y + p.z * v.z) / distance;
        auto was = std::find_if(s.passing.begin(), s.passing.end(), [car](const auto& c) { return c.car == car; });
        SkateSounds::Passing c{car, closing, was != s.passing.end() ? was->whooshedAt : 0};
        float rush = v.Magnitude();
        // Only properly fast, close passes; low and soft (user: too loud, too high).
        if (was != s.passing.end() && was->closing > 0.f && closing <= 0.f && distance < 3.5f && rush > 12.f && now > c.whooshedAt + 2000) {
            c.whooshedAt = now;
            float volume = (0.15f + 0.3f * Ramp(rush, 12.f, 30.f)) * (1.f - 0.5f * Ramp(distance, 1.5f, 3.5f));
            g_sound.Play(PickClip(s.whoosh), volume, 0.66f + 0.08f * Ramp(rush, 12.f, 30.f) + std::uniform_real_distribution<float>(-0.03f, 0.03f)(s.rng));
            if (g_logSounds) Log("Sound: whoosh-by (car %.1f m away at %.0f m/s)", distance, rush);
        }
        nearby.push_back(c);
    }
    s.passing = std::move(nearby);
}

// Skate 3's feel sounds (see SkateSounds): wind, rattle, a tone and cloth
// flapping that grow with speed, powerslide and foot-brake skids, the swell
// just before a big landing, squeaks on hard carves, cars whooshing by and
// the loose board tumbling after a bail.
void UpdateFeel(float dt, const SkFeedback& f, float speed, const CVector& feet) {
    SkateSounds& s = g_sfx;
    bool riding = f.state >= 100 && f.state <= 105, air = f.state >= 200 && f.state <= 202;
    bool grinding = f.state >= 400 && f.state <= 405, bailing = f.state == 300, onBoard = riding || air || grinding;
    ULONGLONG now = GetTickCount64();
    CVector board(f.board_velocity[0], f.board_velocity[1], f.board_velocity[2]);
    // Wind only from above top push speed (8.5 m/s), building slowly to full
    // on a very fast downhill (user, twice: too much, too high, too soon).
    float full = board.Magnitude(), rush = onBoard ? Ramp(full, 9.f, 25.f) : 0.f, level = Ramp(speed, 0.5f, 6.f);
    rush *= rush; // gentle at first
    float target[SkateSounds::kFeelLoops] = {};
    target[SkateSounds::kWind] = 0.3f * rush;
    target[SkateSounds::kFlap] = 0.18f * rush;
    float fast = Ramp(speed, 8.f, 20.f); // the speed rattle: only past top push speed too
    target[SkateSounds::kRattle] = riding && f.wheels > 0 ? 0.2f * fast * fast : 0.f;
    target[SkateSounds::kTone] = onBoard ? 0.08f * Ramp(full, 16.f, 25.f) : 0.f;
    target[SkateSounds::kSlideSkid] = f.state == 101 && speed > 0.5f ? 0.3f + 0.5f * level : 0.f;
    target[SkateSounds::kBrake] = riding && f.state != 101 && f.brake > 0.05f && speed > 0.5f ? std::fmin(1.f, f.brake) * (0.25f + 0.5f * level) : 0.f;
    const float pitch[SkateSounds::kFeelLoops] = {0.6f + 0.12f * rush, 0.75f + 0.15f * fast, 0.8f + 0.1f * rush, 0.7f + 0.15f * rush,
                                                  0.9f + 0.2f * level, 0.9f + 0.2f * level};
    for (int i = 0; i < SkateSounds::kFeelLoops; i++) {
        bool quick = i == SkateSounds::kSlideSkid || i == SkateSounds::kBrake;
        Approach(s.feelVolume[i], target[i], dt, quick ? 18.f : 5.f);
        g_sound.SetLoop(s.feel[i], s.feelVolume[i], pitch[i]);
    }

    // The swell just before a big landing, timed to peak as the wheels hit.
    if (air) {
        s.airTime += dt;
        if (now >= s.airProbeAt) {
            s.airProbeAt = now + 50;
            CColPoint cp{};
            CEntity* hit = nullptr;
            s.groundKnown = CWorld::ProcessVerticalLine(CVector(feet.x, feet.y, feet.z + 0.2f), feet.z - 40.f, cp, hit, true, true, false,
                                                        true, true, false, nullptr);
            if (s.groundKnown) s.groundBelow = cp.m_vecPoint.z;
        }
        float down = -board.z, height = feet.z - s.groundBelow;
        if (!s.prelanded && s.groundKnown && down > 3.5f && s.airTime > 0.45f && height > 0.f) {
            float t = (-down + std::sqrt(down * down + 2.f * 9.81f * height)) / 9.81f; // until the wheels touch
            if (t < 0.25f) {
                s.prelanded = true;
                g_sound.Play(PickClip(s.preland), 0.35f + 0.45f * Ramp(down, 3.5f, 10.f));
                if (g_logSounds) Log("Sound: pre-landing swell (falling %.1f m/s, %.2f s to land)", down, t);
            }
        }
    } else {
        s.airTime = 0.f;
        s.prelanded = false;
        s.groundKnown = false;
    }

    // Truck squeaks on a hard carve.
    float yaw = std::fabs(f.board_spin[2]);
    if (riding && f.wheels >= 4 && speed > 2.5f && yaw > 1.4f && now > s.squeakAt) {
        s.squeakAt = now + 1200;
        if (s.rng() % 10 < 6) {
            g_sound.Play(PickClip(s.squeak), 0.3f + 0.2f * Ramp(yaw, 1.4f, 3.f), std::uniform_real_distribution<float>(0.9f, 1.1f)(s.rng));
            if (g_logSounds) Log("Sound: truck squeak (turning %.1f rad/s)", yaw);
        }
    }

    // The board tumbling away on its own after a bail.
    if (bailing && s.haveLast) {
        float jolt = (board - s.boardVelocity).Magnitude();
        if (jolt > 2.5f && now > s.tumbleAt + 120) {
            s.tumbleAt = now;
            g_sound.Play(PickClip(s.tumble), 0.25f + 0.5f * Ramp(jolt, 2.5f, 8.f), std::uniform_real_distribution<float>(0.9f, 1.1f)(s.rng));
        }
    }
    s.boardVelocity = board;

    if (onBoard) WhooshBys(feet, board);
    else s.passing.clear();
}

void UpdateSounds(float dt, const SkFeedback& f, const CVector* atFeet = nullptr, const SkPushState* replayPush = nullptr) { // atFeet: a replay's (else the skater's now)
    SkateSounds& s = g_sfx;
    if (!s.ready) return;
    const float* r = g_skate.pose.root;
    CVector feet = atFeet ? *atFeet : CVector(r[12], r[13], r[14]);
    float speed = std::sqrt(f.board_velocity[0] * f.board_velocity[0] + f.board_velocity[1] * f.board_velocity[1]);
    float level = Ramp(speed, 0.3f, 8.5f);
    bool riding = f.state >= 100 && f.state <= 105, air = f.state >= 200 && f.state <= 202;
    bool grinding = f.state >= 400 && f.state <= 405, bailing = f.state == 300;
    ULONGLONG now = GetTickCount64();
    SkPushState push{};
    bool havePush = replayPush != nullptr;
    if(replayPush) push=*replayPush;
    else if(!g_replay.active) havePush=g_api.push_state(g_session,&push)==0;
    if(havePush) {
        for(int side=0;side<2;++side) {
            // Counters survive native ticks between host updates. Rewinding a
            // replay/restarting only re-baselines; it never emits catch-up taps.
            uint32_t delta=push.contacts[side]-s.pushContacts[side];
            if(s.havePush && delta>0 && delta<8 && riding) {
                float gain=0.48f+0.18f*Ramp(push.speed,0.f,8.5f);
                g_sound.Play(PickClip(s.pushShoe),gain,std::uniform_real_distribution<float>(0.96f,1.04f)(s.rng));
                if(g_logSounds)Log("Sound: push shoe side %d counter %u delta %u speed %.2f",side,push.contacts[side],delta,push.speed);
            }
            s.pushContacts[side]=push.contacts[side];
        }
        s.havePush=true;
    }
    if ((riding || grinding) && now >= s.probeAt) {
        ProbeGround(feet);
        s.probeAt = now + 120;
    }

    // The wheels: the ground's loop, a slow and a fast take blended by speed,
    // faster and louder the faster the board rolls.
    bool rolling = riding && f.wheels > 0 && speed > 0.3f;
    float fast = Ramp(speed, 1.5f, 5.f), pitch = 0.82f + 0.36f * level;
    for (int g = 0; g < kGrounds; g++) {
        bool slow = s.roll[g][1] >= 0;
        for (int k = 0; k < 2; k++) {
            float target = 0.f;
            if (rolling && g == s.ground) target = kRollGain[g] * (0.3f + 0.7f * level) * (slow ? (k == 0 ? fast : 1.f - fast) : k == 0);
            Approach(s.rollVolume[g][k], target, dt, target > s.rollVolume[g][k] ? 14.f : 9.f);
            g_sound.SetLoop(s.roll[g][k], s.rollVolume[g][k], pitch);
        }
    }
    // Brick joints and sidewalk cracks clicking under the wheels.
    if (rolling && (s.ground == kBrick || s.ground == kConcrete) && !s.seam.empty()) {
        s.seamTravel += speed * dt;
        if (s.seamTravel >= s.seamEvery) {
            s.seamTravel = 0.f;
            float spacing = s.ground == kBrick ? 0.3f : 1.6f;
            s.seamEvery = spacing * std::uniform_real_distribution<float>(0.85f, 1.2f)(s.rng);
            g_sound.Play(PickClip(s.seam), (s.ground == kBrick ? 0.25f : 0.18f) + 0.3f * level, 0.9f + 0.2f * level);
        }
    }
    // The wheels spinning down in the air.
    if (air) {
        if (s.airVolume == 0.f && s.airStart == 0.f) s.airStart = 0.08f + 0.22f * level;
        s.airStart = std::fmax(0.f, s.airStart - dt * 0.12f);
    } else {
        s.airStart = 0.f;
    }
    Approach(s.airVolume, air ? s.airStart : 0.f, dt, 10.f);
    g_sound.SetLoop(s.air, s.airVolume, 0.9f + 0.3f * level);

    // Grinds: metal on rails, concrete on ledges.
    Approach(s.grindVolume, grinding ? 0.45f + 0.4f * Ramp(speed, 0.5f, 6.f) : 0.f, dt, grinding ? 20.f : 12.f);
    g_sound.SetLoop(s.grind, s.grindVolume, 0.9f + 0.2f * level);

    // A bail: the body sliding along the ground, and thumping into it.
    CVector rider(f.rider_velocity[0], f.rider_velocity[1], f.rider_velocity[2]);
    float slide = bailing && std::fabs(rider.z) < 1.5f ? Ramp(std::sqrt(rider.x * rider.x + rider.y * rider.y), 1.f, 7.f) : 0.f;
    Approach(s.slideVolume, 0.6f * slide, dt, 10.f);
    g_sound.SetLoop(s.slide, s.slideVolume, 1.f);
    if (bailing && s.haveLast) {
        float jolt = (rider - s.riderVelocity).Magnitude();
        if (jolt > 3.f && now > s.bodyHitAt + 150) {
            s.bodyHitAt = now;
            g_sound.Play(PickClip(s.body), std::fmin(1.f, 0.3f + jolt / 12.f), std::uniform_real_distribution<float>(0.9f, 1.1f)(s.rng));
        }
    }
    s.riderVelocity = rider;
    if (s.boardAt && now >= s.boardAt) { // the board clattering away after a bail
        s.boardAt = 0;
        g_sound.Play(PickClip(s.board), 0.8f);
    }

    // Moments: pops, flips, landings, grind starts, bails.
    if (s.haveLast) {
        auto vary = [&] { return std::uniform_real_distribution<float>(0.95f, 1.05f)(s.rng); };
        if (f.pops != s.last.pops) {
            g_sound.Play(PickClip(s.pop), 0.65f + 0.35f * Ramp(f.pop_speed, 1.f, 5.f), vary());
            g_sound.Play(PickClip(s.rattle), 0.3f, vary()); // the board rattling as it leaves
            g_sound.Play(PickClip(s.cloth), 0.3f, vary());
            if (g_logSounds) Log("Sound: pop (%.1f m/s up)", f.pop_speed);
        }
        if (f.dismounts != s.last.dismounts) { // Y: stepping off, the board kicked up
            g_sound.Play(PickClip(s.pop), 0.6f, vary());
            g_sound.Play(PickClip(s.cloth), 0.25f, vary());
            if (g_logSounds) Log("Sound: dismount pop");
        }
        if (f.landings != s.last.landings && f.landing_speed > 0.8f) {
            g_sound.Play(PickClip(s.land), 0.4f + 0.6f * Ramp(f.landing_speed, 1.f, 8.f), vary());
            if (g_logSounds) Log("Sound: landing (%.1f m/s) on %s", f.landing_speed, kGroundNames[s.ground]);
        }
        if (f.grinds != s.last.grinds) {
            ProbeGround(feet);
            const std::vector<int>& loops = s.grinds[s.metal && !s.grinds[1].empty() ? 1 : 0];
            if (s.grind >= 0 && s.grindVolume > 0.f) g_sound.SetLoop(s.grind, 0.f, 1.f);
            s.grind = loops.empty() ? -1 : loops[s.rng() % loops.size()];
            s.grindVolume = 0.f;
            g_sound.Play(PickClip(s.land), 0.5f, vary());
            if (g_logSounds) Log("Sound: grind (%s)", s.metal ? "metal" : "concrete");
        }
        if (f.bails != s.last.bails) {
            g_sound.Play(PickClip(s.bail), 0.5f + 0.5f * Ramp(f.bail_speed, 1.f, 9.f), vary());
            s.boardAt = now + 250;
            if (g_logSounds) Log("Sound: bail (%.1f m/s)", f.bail_speed);
        }
    }
    float spin = std::sqrt(f.board_spin[0] * f.board_spin[0] + f.board_spin[1] * f.board_spin[1] + f.board_spin[2] * f.board_spin[2]);
    if (air && !s.flipped && spin > 9.f) { // the board flipping or spinning: one whoosh per air
        s.flipped = true;
        g_sound.Play(PickClip(spin > 24.f && !s.flipFast.empty() ? s.flipFast : s.flip), 0.75f);
        g_sound.Play(PickClip(s.cloth), 0.45f); // his clothes whipping round with the trick
        if (g_logSounds) Log("Sound: flip (board spinning at %.0f rad/s)", spin);
    }
    if (!air) s.flipped = false;
    UpdateFeel(dt, f, speed, feet);
    s.last = f;
    s.haveLast = true;
}

// --------------------------------------------------------------- skate radio

// While skating the radio plays as it would in a car: GTA's stations through
// the game's own radio (it runs on foot too), and SK8-FM, Skate 3's licensed
// soundtrack (skate-audio\sk8fm, made by Setup), through our own player.
// LB + D-pad left/right changes station; Skate 3 itself only uses LB with
// D-pad up and down (its session markers), and the game's pad is blocked.
constexpr int kStationOff = 0, kStationSk8 = 100;

struct SkateRadio {
    std::vector<int> stations; // GTA's 1-12, then SK8-FM, then off
    std::vector<std::wstring> songs;
    Station sk8;
    int index = 0;             // the station picked
    int playing = -1;          // the one on now, -1 for none
    ULONGLONG tuneAt = 0;      // a new pick is tuned in after a short pause, like a car's
    ULONGLONG nameUntil = 0;   // the station's name shows until then
    WORD buttons = 0;          // the pad last frame
    int song = -1;             // SK8-FM's song, as last logged
    bool built = false;
} g_radio;

std::string StationName(int id) {
    if (id == kStationSk8) return "SK8-FM";
    if (id == kStationOff) return "Radio Off";
    const char* name = AERadioTrackManager.GetRadioStationName(static_cast<signed char>(id));
    return name && *name ? name : "Radio " + std::to_string(id);
}

void BuildStations() {
    SkateRadio& r = g_radio;
    r.built = true;
    r.songs.clear();
    for (int i = 1; i <= 99; i++) {
        wchar_t name[16];
        swprintf(name, 16, L"\\%02d.m4a", i);
        std::wstring path = g_cfg.audioDir + L"\\sk8fm" + name;
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) break;
        r.songs.push_back(path);
    }
    r.stations.clear();
    for (int id = 1; id <= 11; id++) r.stations.push_back(id);
    uint16_t userTracks = *reinterpret_cast<const uint16_t*>(0xB6B976); // AEUserRadioTrackManager.m_nUserTracksCount
    if (userTracks > 0) r.stations.push_back(12);
    if (!r.songs.empty()) r.stations.push_back(kStationSk8);
    r.stations.push_back(kStationOff);
    int want = _wcsicmp(g_cfg.radioStation.c_str(), L"sk8fm") == 0 ? kStationSk8
               : _wcsicmp(g_cfg.radioStation.c_str(), L"off") == 0 ? kStationOff
                                                                     : _wtoi(g_cfg.radioStation.c_str());
    if (want == kStationSk8 && r.songs.empty()) want = 1;
    auto it = std::find(r.stations.begin(), r.stations.end(), want);
    r.index = it != r.stations.end() ? static_cast<int>(it - r.stations.begin()) : 0;
    Log("Skate radio: %zu stations, SK8-FM has %zu songs; starting on %s", r.stations.size(), r.songs.size(),
        StationName(r.stations[r.index]).c_str());
}

// GTA's radio only plays for a player in a car: every frame it checks the
// radio settings of the player's car (CAERadioTrackManager::CheckForPause)
// and turns itself off when there are none, a quarter second after it
// starts on foot. While a GTA station plays on the board, those settings
// point at this stand-in car radio.
tVehicleAudioSettings g_boardRadio{};

void UseBoardRadio(bool on, int station) {
    tVehicleAudioSettings*& current = CAEVehicleAudioEntity::s_pVehicleAudioSettingsForRadio;
    if (on) {
        g_boardRadio.m_nRadioType = RADIO_CIVILIAN;
        g_boardRadio.m_nRadioID = static_cast<eRadioID>(station);
        g_boardRadio.m_fBassEq = 1.f;
        if (!current || current == &g_boardRadio) current = &g_boardRadio;
    } else if (current == &g_boardRadio) {
        current = nullptr;
    }
}

// Puts station `id` on (-1: nothing).
void Tune(int id) {
    SkateRadio& r = g_radio;
    if (id == r.playing) return;
    if (r.playing == kStationSk8) r.sk8.Stop(CTimer::m_snTimeInMilliseconds);
    if (id == kStationSk8 || id <= kStationOff) {
        if (r.playing > kStationOff && r.playing != kStationSk8) AudioEngine.StopRadio(nullptr, false);
        UseBoardRadio(false, 0);
    }
    r.playing = id;
    if (id == kStationSk8) {
        r.sk8.Start(g_sound, r.songs, CTimer::m_snTimeInMilliseconds);
    } else if (id > kStationOff) {
        UseBoardRadio(true, id);
        AudioEngine.StartRadio(id, 0);
    }
    Log("Skate radio: %s", id < 0 ? "off (stopped skating)" : StationName(id).c_str());
}

void StartRadio() {
    if (!g_cfg.radio) return;
    if (!g_radio.built) BuildStations();
    g_radio.tuneAt = 0;
    g_radio.nameUntil = GetTickCount64() + 2500;
    Tune(g_radio.stations[g_radio.index]);
}

void StopRadio() {
    if (g_radio.playing >= 0) Tune(-1);
}

// LB + D-pad left/right, read from the pad Skate reads.
void UpdateRadio() {
    SkateRadio& r = g_radio;
    if (!g_cfg.radio || r.stations.empty()) return;
    XINPUT_STATE pad{};
    int controller = g_api.controller(g_session);
    WORD buttons = controller >= 0 && XInputGetState(static_cast<DWORD>(controller), &pad) == ERROR_SUCCESS ? pad.Gamepad.wButtons : 0;
    WORD pressed = buttons & ~r.buttons;
    r.buttons = buttons;
    ULONGLONG now = GetTickCount64();
    if ((buttons & XINPUT_GAMEPAD_LEFT_SHOULDER) && !g_aim.active) { // aiming, LB fires
        int step = (pressed & XINPUT_GAMEPAD_DPAD_RIGHT) ? 1 : (pressed & XINPUT_GAMEPAD_DPAD_LEFT) ? -1 : 0;
        if (step) {
            int n = static_cast<int>(r.stations.size());
            r.index = (r.index + step + n) % n;
            r.tuneAt = now + 600;
            r.nameUntil = now + 2500;
            int id = r.stations[r.index];
            std::wstring saved = id == kStationSk8 ? L"sk8fm" : id == kStationOff ? L"off" : std::to_wstring(id);
            WritePrivateProfileStringW(L"Skate", L"RadioStation", saved.c_str(), (g_dir + L"\\SanAnskateas.ini").c_str());
            g_cfg.radioStation = saved;
        }
    }
    if (r.tuneAt && now >= r.tuneAt) {
        r.tuneAt = 0;
        Tune(r.stations[r.index]);
    }
    int song = r.playing == kStationSk8 ? r.sk8.Song() : -1;
    if (song != r.song && song >= 0) {
        int at = static_cast<int>(r.sk8.Position() / 1000);
        Log("SK8-FM: song %d of %zu, from %d:%02d", song + 1, r.songs.size(), at / 60, at % 60);
    }
    r.song = song;
    static ULONGLONG checkAt = 0;
    if (g_logSounds && r.playing >= 0 && now >= checkAt) { // test runs: is the station still on?
        checkAt = now + 1000;
        int at = static_cast<int>(r.sk8.Position() / 1000);
        Log("Radio check: %s; GTA radio %s (station %d); SK8-FM song %d at %d:%02d", StationName(r.playing).c_str(),
            AudioEngine.IsRadioOn() ? "on" : "off", AudioEngine.GetCurrentRadioStationID(), song + 1, at / 60, at % 60);
    }
}

// ----------------------------------------------------------------- score HUD

// Skate 3's score while skating, in Grove Street green: the tricks of the
// current line as Skate 3 names them, the line's points and multiplier with
// its draining timer, points popping up as sequences land, and the session's
// total. Holding LB shows Skate 3's D-pad menu: session markers and the radio.
std::unordered_map<uint32_t, std::string> g_trickNames; // Skate 3's English texts by EA string hash

uint32_t EaHash(const char* s) {
    uint32_t h = 0xFFFFFFFFu;
    for (; *s; s++) h = h * 33 + static_cast<uint8_t>(*s);
    return h;
}

void LoadTrickNames() {
    std::ifstream f(g_cfg.audioDir + L"\\trick-names.txt");
    std::string line;
    while (std::getline(f, line)) {
        size_t tab = line.find('\t');
        if (tab == 8) g_trickNames[static_cast<uint32_t>(strtoul(line.substr(0, 8).c_str(), nullptr, 16))] = line.substr(9);
    }
    Log("Trick names: %zu texts from Skate 3", g_trickNames.size());
}

// The text for a trick's Skate 3 label key (ID_TRICK_FLIP_KICKFLIP ->
// Kickflip), with Fakie or Switch in front as Skate 3 does.
std::string TrickName(const char* key, uint32_t stance) {
    std::string name;
    auto it = g_trickNames.find(EaHash(key));
    if (it != g_trickNames.end()) {
        name = it->second;
    } else { // no text table: make the key readable
        std::string k = key;
        for (const char* prefix : {"ID_TRICK_", "ID_", "TRICK_"}) {
            if (k.rfind(prefix, 0) == 0) k = k.substr(strlen(prefix));
        }
        bool start = true;
        for (char c : k) {
            if (c == '_') {
                name += ' ';
                start = true;
            } else {
                name += start ? c : static_cast<char>(tolower(static_cast<unsigned char>(c)));
                start = false;
            }
        }
    }
    if (name.empty()) name = "Trick";
    auto starts = [&](const char* w) { return _strnicmp(name.c_str(), w, strlen(w)) == 0; };
    if ((stance & 2) && !starts("Fakie")) name = "Fakie " + name;
    else if ((stance & 1) && !starts("Switch")) name = "Switch " + name;
    return name;
}

std::string Points(float v) {
    long long n = std::llround(std::fmax(v, 0.f));
    std::string digits = std::to_string(n), out;
    for (size_t i = 0; i < digits.size(); i++) {
        if (i && (digits.size() - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return out;
}

// A combo's points count once CJ rolls away from it on all four wheels with
// nothing still going (no manual, no grind), for this long. Skate 3 itself
// publishes each sequence as it ends, mid-combo too. Skate grades and scores
// a landing ~0.03 s after touchdown; 0.1 s more only rides out the wheels'
// bounce (user: 0.35 s made the grade pop up late).
constexpr float kComboSettle = 0.1f; // s

struct ScoreHud {
    SkScore now{}, last{};
    bool haveLast = false;
    std::vector<std::string> feed; // the combo's tricks, oldest first
    bool bailed = false;           // the feed shows a bail
    ULONGLONG feedAt = 0;          // its last change
    float total = 0.f;             // the SCORE shown: every combo landed this session
    float counted = 0.f;           // Skate's sequence points already counted (or lost) when the combo began
    bool combo = false;            // tricks or points since then
    float settle = 0.f;            // how long the board has rolled with the combo over
    float line = 0.f;              // combos counted in this line: shown with the multiplier till its timer runs out
    float glow = 0.f;              // the last line's points, lit up as it ended
    float shownPeak = 0.f;         // the most the combo showed before it was counted (log: interiors showed more than landed)
    float sequencePeak = 0.f;      // Skate's running sequence points at their highest, same combo
    ULONGLONG glowAt = 0;          // when it ended (0: nothing lit)
    struct Popup {
        std::string text;
        const char* grade; // how the combo landed, beside its points
        CRGBA colour;
        ULONGLONG at;
        CRGBA gradeColour;
    };
    std::vector<Popup> popups;
    SkMarker marker{};
} g_hud;

const CRGBA kGrove(64, 196, 84, 255);       // Grove Street green
const CRGBA kGroveDark(18, 82, 34, 255);
const CRGBA kBailRed(214, 64, 52, 255);
const CRGBA kNeon(110, 255, 135, 255);      // the glow of a finished line
constexpr float kLineHold = 1.5f;           // s a line without a timer shows its points before it ends
constexpr float kGlowTime = 2.6f;           // s a finished line's points glow, flash and fade
constexpr float kGlowLevel = 0.6f;          // the glow's brightness (user: 40% under the first try)

const char* LandingGrade(uint32_t grade) {
    switch (grade) {
    case 1: return "Clean";
    case 2: return "Okay";
    case 3: return "Sketchy";
    default: return nullptr;
    }
}

CRGBA GradeColour(uint32_t grade) {
    return grade == 1 ? kGrove : grade == 3 ? kBailRed : CRGBA(255, 255, 255, 255);
}

void UpdateHud(float dt, const SkFeedback& f) {
    ScoreHud& h = g_hud;
    SkScore s{};
    if (g_api.score(g_session, &s) != 0) return;
    g_api.marker(g_session, &h.marker);
    ULONGLONG now = GetTickCount64();
    if (!h.haveLast) {
        h.last = s;
        h.counted = s.total;
        h.haveLast = true;
    }
    // A combo begun after the last line ran out starts a new line: a fresh
    // feed and amount.
    auto begin = [&] {
        if (!h.combo && (h.bailed || s.line_time <= 0.f)) {
            h.feed.clear();
            h.bailed = false;
            h.line = 0.f;
        }
        h.combo = true;
    };
    // The feed follows every trick as Skate 3 announces it.
    bool converted = s.converts != h.last.converts;
    if (converted && !h.feed.empty() && !h.bailed) h.feed.back() = TrickName(s.trick, s.stance);
    if (s.tricks != h.last.tricks) {
        std::string name = TrickName(s.trick, s.stance);
        begin();
        if (!(converted && !h.feed.empty() && h.feed.back() == name)) h.feed.push_back(name);
        h.feedAt = now;
    }
    if (s.total > h.counted + 0.5f && !h.combo) begin();
    if (h.combo) {
        h.shownPeak = std::fmax(h.shownPeak, s.total - h.counted + (s.sequence_active ? s.sequence : 0.f));
        if (s.sequence_active) h.sequencePeak = std::fmax(h.sequencePeak, s.sequence);
    }
    // A bail, or leaving the board, loses the combo: no points, no grade.
    bool bailing = f.state == 300 || s.bails != h.last.bails;
    if (s.multiplier > h.last.multiplier + 0.01f && !bailing && g_cfg.sounds) PlayComboSound(s.multiplier);
    if (bailing || (f.state >= 500 && f.state < 600)) {
        // Which way a combo was lost, in the log (interiors lost points on
        // landing, user 2026-10-09: find out how).
        if (h.combo) {
            Log("Score: combo lost (%s; Skate state %u, %u wheels, its sequence %s, %s points pending) at %.2f %.2f %.2f, area %d",
                f.state == 300 ? "bail" : s.bails != h.last.bails ? "Skate closed the sequence as a bail" : "off the board", f.state, f.wheels,
                s.sequence_active ? "running" : "over", Points(s.total - h.counted + (s.sequence_active ? s.sequence : 0.f)).c_str(),
                g_skate.pose.root[12], g_skate.pose.root[13], g_skate.pose.root[14], static_cast<int>(CGame::currArea));
        }
        if (h.combo && bailing) {
            h.bailed = true;
            h.feedAt = now;
            h.popups.push_back({"BAIL", nullptr, kBailRed, now, kBailRed});
        }
        h.counted = s.total;
        h.combo = false;
        h.settle = 0.f;
        h.line = 0.f;
        h.shownPeak = h.sequencePeak = 0.f;
    }
    // Rolling on away from the combo: its points count, graded by how the
    // last landing went.
    bool riding = f.state >= 100 && f.state <= 105;
    h.settle = h.combo && !s.sequence_active && riding && f.wheels >= 4 ? h.settle + dt : 0.f;
    if (h.settle >= kComboSettle) {
        float points = s.total - h.counted;
        if (points >= 1.f) {
            h.total += points;
            h.line += points;
            h.popups.push_back({"+" + Points(points), LandingGrade(f.landing_grade), kGrove, now, GradeColour(f.landing_grade)});
            Log("Score: +%s %s (line %s), area %d; shown up to %s before landing (Skate's sequence peaked at %s, multiplier %.1f)",
                Points(points).c_str(), LandingGrade(f.landing_grade), Points(h.line).c_str(), static_cast<int>(CGame::currArea),
                Points(h.shownPeak).c_str(), Points(h.sequencePeak).c_str(), s.multiplier);
        } else {
            Log("Score: combo landed with no points (Skate's total %s, counted %s, %zu tricks in the feed), area %d", Points(s.total).c_str(),
                Points(h.counted).c_str(), h.feed.size(), static_cast<int>(CGame::currArea));
        }
        h.counted = s.total;
        h.combo = false;
        h.settle = 0.f;
        h.feedAt = now;
        h.shownPeak = h.sequencePeak = 0.f;
    }
    bool running = s.sequence_active || h.combo || s.line_time > 0.f;
    // The line is over (its timer ran out, or a line without one has had its
    // moment): its points light up and fade, and its tricks fade with them.
    bool timerOut = h.last.line_time > 0.f, held = now >= h.feedAt + static_cast<ULONGLONG>(kLineHold * 1000.f);
    if (!running && h.line >= 1.f && !h.bailed && (timerOut || held)) {
        h.glow = h.line;
        h.glowAt = now;
        h.line = 0.f;
        h.feedAt = now - 1500; // the feed's fade-out starts now
        if (g_logSounds) Log("Line over: %s points", Points(h.glow).c_str());
    }
    bool newPoints = h.combo && s.total - h.counted + (s.sequence_active ? s.sequence : 0.f) >= 1.f; // a new line's amount is up
    if (h.glowAt && (newPoints || now > h.glowAt + static_cast<ULONGLONG>(kGlowTime * 1000.f))) h.glowAt = 0;
    if (!running && !h.feed.empty() && now > h.feedAt + 2500) {
        h.feed.clear();
        h.bailed = false;
        h.line = 0.f;
    }
    while (!h.popups.empty() && now > h.popups.front().at + 1600) h.popups.erase(h.popups.begin());
    h.last = h.now = s;
}

// Off the board: an unfinished combo is lost; the session's SCORE stays.
void ResetHud() {
    g_hud.feed.clear();
    g_hud.popups.clear();
    g_hud.bailed = false;
    g_hud.haveLast = false;
    g_hud.combo = false;
    g_hud.settle = 0.f;
    g_hud.line = 0.f;
    g_hud.glowAt = 0;
    g_hud.marker = SkMarker{};
}

void Text(float x, float y, float size, const std::string& text, CRGBA colour, eFontAlignment align, short style = FONT_SUBTITLES,
          float u = 1.f) {
    CFont::SetFontStyle(style);
    CFont::SetProportional(true);
    CFont::SetBackground(false, false);
    CFont::SetOrientation(align);
    CFont::SetWrapx(SCREEN_WIDTH * 2.f);
    CFont::SetCentreSize(SCREEN_WIDTH * 2.f);
    CFont::SetRightJustifyWrap(0.f);
    CFont::SetScale(size * 0.5f * u, size * u);
    CFont::SetEdge(1);
    CFont::SetDropColor(CRGBA(0, 0, 0, colour.a));
    CFont::SetColor(colour);
    CFont::PrintString(x, y, text.c_str());
}

void Box(float x0, float y0, float x1, float y1, CRGBA colour) {
    CSprite2d::DrawRect(CRect(x0, y0, x1, y1), colour);
}

// Untextured triangles on screen, shaded between their corners' colours.
class Shapes {
public:
    void Tri(float ax, float ay, CRGBA ac, float bx, float by, CRGBA bc, float cx, float cy, CRGBA cc) {
        if (n_ + 3 > kMax) return;
        Put(ax, ay, ac);
        Put(bx, by, bc);
        Put(cx, cy, cc);
    }
    void Draw() {
        void *cull = nullptr, *shade = nullptr; // the triangles wind both ways; GTA draws its HUD flat-shaded
        bool gotCull = RwRenderStateGet(rwRENDERSTATECULLMODE, &cull) != 0;
        bool gotShade = RwRenderStateGet(rwRENDERSTATESHADEMODE, &shade) != 0;
        RwRenderStateSet(rwRENDERSTATECULLMODE, reinterpret_cast<void*>(rwCULLMODECULLNONE));
        RwRenderStateSet(rwRENDERSTATESHADEMODE, reinterpret_cast<void*>(rwSHADEMODEGOURAUD));
        RwRenderStateSet(rwRENDERSTATETEXTURERASTER, nullptr);
        RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, reinterpret_cast<void*>(TRUE));
        RwRenderStateSet(rwRENDERSTATESRCBLEND, reinterpret_cast<void*>(rwBLENDSRCALPHA));
        RwRenderStateSet(rwRENDERSTATEDESTBLEND, reinterpret_cast<void*>(rwBLENDINVSRCALPHA));
        RwIm2DRenderPrimitive(rwPRIMTYPETRILIST, v_, n_);
        if (gotCull) RwRenderStateSet(rwRENDERSTATECULLMODE, cull);
        if (gotShade) RwRenderStateSet(rwRENDERSTATESHADEMODE, shade);
    }

private:
    static constexpr int kMax = 96;
    RwIm2DVertex v_[kMax];
    int n_ = 0;
    void Put(float x, float y, CRGBA c) {
        RwIm2DVertex& p = v_[n_++];
        RwIm2DVertexSetScreenX(&p, x);
        RwIm2DVertexSetScreenY(&p, y);
        RwIm2DVertexSetScreenZ(&p, CSprite2d::NearScreenZ);
        RwIm2DVertexSetRecipCameraZ(&p, CSprite2d::RecipNearClip);
        RwIm2DVertexSetU(&p, 0.f, CSprite2d::RecipNearClip);
        RwIm2DVertexSetV(&p, 0.f, CSprite2d::RecipNearClip);
        RwIm2DVertexSetIntRGBA(&p, c.r, c.g, c.b, c.a);
    }
};

// A soft light: solid over the box, fading to nothing `pad` beyond it, with
// rounded corners.
void SoftLight(float x0, float y0, float x1, float y1, float pad, CRGBA c) {
    CRGBA o(c.r, c.g, c.b, 0);
    Shapes s;
    s.Tri(x0, y0, c, x1, y0, c, x1, y1, c);
    s.Tri(x0, y0, c, x1, y1, c, x0, y1, c);
    s.Tri(x0, y0 - pad, o, x1, y0 - pad, o, x1, y0, c); // above
    s.Tri(x0, y0 - pad, o, x1, y0, c, x0, y0, c);
    s.Tri(x0, y1, c, x1, y1, c, x1, y1 + pad, o); // below
    s.Tri(x0, y1, c, x1, y1 + pad, o, x0, y1 + pad, o);
    s.Tri(x0 - pad, y0, o, x0, y0, c, x0, y1, c); // left
    s.Tri(x0 - pad, y0, o, x0, y1, c, x0 - pad, y1, o);
    s.Tri(x1, y0, c, x1 + pad, y0, o, x1 + pad, y1, o); // right
    s.Tri(x1, y0, c, x1 + pad, y1, o, x1, y1, c);
    const float corners[4][3] = {{x0, y0, 3.14159f}, {x1, y0, 4.71239f}, {x1, y1, 0.f}, {x0, y1, 1.5708f}};
    for (const auto& k : corners) { // a quarter circle fading out from each corner
        for (int i = 0; i < 4; i++) {
            float a0 = k[2] + i * 0.392699f, a1 = a0 + 0.392699f;
            s.Tri(k[0], k[1], c, k[0] + pad * std::cos(a0), k[1] + pad * std::sin(a0), o, k[0] + pad * std::cos(a1),
                  k[1] + pad * std::sin(a1), o);
        }
    }
    s.Draw();
}

// Points lit like a neon sign, centred on x: a green light behind them, a
// halo of green copies around them and a pale core with a green rim.
// `light` is how bright the glow is (1 steady, more in a flash), `alpha` how
// visible it all is.
void NeonText(float x, float y, float size, const std::string& text, float light, float alpha, float u) {
    auto a = [&](float v) { return static_cast<unsigned char>(std::fmin(255.f, std::fmax(0.f, v * alpha))); };
    CFont::SetFontStyle(FONT_PRICEDOWN);
    CFont::SetProportional(true);
    CFont::SetBackground(false, false);
    CFont::SetOrientation(ALIGN_CENTER);
    CFont::SetWrapx(SCREEN_WIDTH * 2.f);
    CFont::SetCentreSize(SCREEN_WIDTH * 2.f);
    CFont::SetRightJustifyWrap(0.f);
    CFont::SetScale(size * 0.5f * u, size * u);
    float halfW = CFont::GetStringWidth(text.c_str(), true) * 0.5f, height = 18.f * size * u;
    // The light behind, brightest on the text: a wide faint one, a tight bright one.
    float y0 = y + height * 0.15f, y1 = y + height * 0.85f;
    SoftLight(x - halfW, y0, x + halfW, y1, 26.f * u * light, CRGBA(kNeon.r, kNeon.g, kNeon.b, a(34.f * kGlowLevel * light)));
    SoftLight(x - halfW * 0.8f, y0, x + halfW * 0.8f, y1, 10.f * u, CRGBA(kNeon.r, kNeon.g, kNeon.b, a(48.f * kGlowLevel * light)));
    // The halo: copies around the text, fainter further out.
    CFont::SetEdge(0);
    const float ring[2] = {1.6f * u, 3.4f * u}, ringAlpha[2] = {95.f, 38.f};
    for (int r = 0; r < 2; r++) {
        CFont::SetColor(CRGBA(kNeon.r, kNeon.g, kNeon.b, a(ringAlpha[r] * kGlowLevel * std::fmin(light, 1.6f))));
        for (int i = 0; i < 8; i++) {
            float angle = i * 0.785398f;
            CFont::PrintString(x + ring[r] * std::cos(angle), y + ring[r] * std::sin(angle), text.c_str());
        }
    }
    // The core: black letters with a neon-green rim (user's call).
    CFont::SetEdge(1);
    CFont::SetDropColor(CRGBA(kNeon.r, kNeon.g, kNeon.b, a(255.f)));
    CFont::SetColor(CRGBA(0, 0, 0, a(255.f)));
    CFont::PrintString(x, y, text.c_str());
}

// Skate 3's D-pad menu while LB is held, in the bottom right corner:
// session markers up and down, the radio left and right.
void DrawMarkerMenu(float screenU) {
    const SkMarker& m = g_hud.marker;
    float u = screenU * 0.8f; // 80% of its first size
    float cx = SCREEN_WIDTH - 80.f * screenU, cy = SCREEN_HEIGHT - 75.f * screenU, cell = 26.f * u, gap = 3.f * u;
    struct Arm {
        float dx, dy;
        std::string label;
        bool enabled;
        eFontAlignment align;
    } arms[4] = {
        {0, -1, "Go to marker (hold)", m.can_return != 0, ALIGN_CENTER},
        {0, 1, "Set marker", m.can_place != 0, ALIGN_CENTER},
        {-1, 0, "Station", true, ALIGN_RIGHT},
        {1, 0, "Station", true, ALIGN_LEFT},
    };
    Box(cx - cell * 0.5f, cy - cell * 0.5f, cx + cell * 0.5f, cy + cell * 0.5f, CRGBA(10, 30, 14, 170));
    for (const Arm& a : arms) {
        float x = cx + a.dx * (cell + gap), y = cy + a.dy * (cell + gap);
        CRGBA fill = a.enabled ? CRGBA(kGrove.r, kGrove.g, kGrove.b, 215) : CRGBA(70, 70, 70, 170);
        Box(x - cell * 0.5f, y - cell * 0.5f, x + cell * 0.5f, y + cell * 0.5f, CRGBA(0, 0, 0, 200));
        Box(x - cell * 0.5f + gap * 0.5f, y - cell * 0.5f + gap * 0.5f, x + cell * 0.5f - gap * 0.5f, y + cell * 0.5f - gap * 0.5f, fill);
        // The arrow: a triangle pointing out from the middle.
        float t = cell * 0.22f, sx = -a.dy, sy = a.dx;
        float tipX = x + a.dx * t, tipY = y + a.dy * t, baseX = x - a.dx * t * 0.7f, baseY = y - a.dy * t * 0.7f;
        CSprite2d::Draw2DPolygon(tipX, tipY, tipX, tipY, baseX + sx * t, baseY + sy * t, baseX - sx * t, baseY - sy * t,
                                 CRGBA(255, 255, 255, 255));
        CRGBA labelColour = a.enabled ? CRGBA(255, 255, 255, 255) : CRGBA(150, 150, 150, 255);
        float lx = x + a.dx * (cell * 0.5f + 6.f * u), ly = y + a.dy * (cell * 0.5f + 4.f * u) - 7.f * u;
        if (a.dy > 0) ly = y + cell * 0.5f + 4.f * u;
        if (a.dy < 0) ly = y - cell * 0.5f - 18.f * u;
        Text(lx, ly, 0.7f, a.label, labelColour, a.align, FONT_SUBTITLES, u);
    }
    if (m.progress > 0.f) { // holding to go back to the marker
        float x0 = cx - cell * 0.5f, y = cy - (cell + gap) - cell * 0.5f - 3.f * u;
        Box(x0, y, x0 + cell, y + 2.f * u, CRGBA(0, 0, 0, 200));
        Box(x0, y, x0 + cell * std::fmin(m.progress, 1.f), y + 2.f * u, CRGBA(255, 255, 255, 255));
    }
    if (g_cfg.radio && !g_radio.stations.empty()) {
        Text(cx, cy + (cell + gap) * 1.5f + 20.f * u, 0.8f, StationName(g_radio.stations[g_radio.index]), kGrove, ALIGN_CENTER,
             FONT_MENU, u);
    }
}

// ------------------------------------------------------ object dropper menu

// LB + X opens it while skating (dropper.h has the objects). The skater
// pauses (no engine steps, sounds quiet, his input dropped) and a build
// camera locks on to the preview: the picked object standing where it would
// drop, outlined green (red: can't drop there). With collision on (the
// default; L3 toggles it) the preview tilts with the ground's slope and is
// crammed down onto the ground (drop_place.h), stands on dropped objects and
// won't be pushed into walls; off, it goes anywhere. D-pad up/down picks the
// object (below the last: "Clear all objects", A twice), left/right the
// group. LS moves the preview (relative to the camera, up to kDropReach from
// the skater; held over 2 s it speeds up), RS swings the camera round it,
// LB/RB rotate it 5 degrees (held: 12 steps a second after 0.2 s) about the
// axis BACK picks (turn, tilt, roll), LT/RT lower/raise it, R3
// resets the rotation (facing north, 0) and height; A drops, X removes the nearest one, Y undoes the
// last, B closes. Every angle (the player's and the followed slope) is a
// whole number of degrees on the 5-degree grid.
struct DropMenu {
    bool open = false;
    bool hint = false;        // LB held while skating, menu closed: "{X} Object dropper" above the D-pad HUD
    WORD buttons = 0;         // last frame's
    bool lbReleased = false;  // since opening: LB rotates only after that
    float lbHeld = 0.f, rbHeld = 0.f; // s held: past kDropHoldDelay they keep rotating
    float lbDue = 0.f, rbDue = 0.f;   // steps owed to the held button
    float lsHeld = 0.f;       // s LS has been pushed: past kDropBoostAfter the preview speeds up
    std::vector<std::string> groups;
    std::vector<std::vector<int>> items; // the kinds in each group, objects.txt order
    int group = 0;
    std::vector<int> item;    // per group
    bool clearRow = false;
    ULONGLONG confirmUntil = 0; // "Clear all objects" waits for a second A until then
    CVector at;               // the preview's ground point (x, y)
    float rest = 0.f;         // the height it rests at (before `height`)
    float height = 0.f;       // LT/RT
    int yaw = 0, pitch = 0, roll = 0;   // degrees, the player's (drop_place grid)
    int slopePitch = 0, slopeRoll = 0;  // degrees, the ground slope it follows (grid too)
    bool blocked = false;     // something tall stands under its base where it is
    int axis = 0;             // LB/RB rotate about: 0 turn, 1 tilt, 2 roll
    bool collide = true;      // L3
    int kind = -1;
    dropper::Basis pose;
    bool ground = false;      // ground found under the preview
    std::string note;         // "Dropped", "Full"... for a moment
    CRGBA noteColour;
    ULONGLONG noteUntil = 0;
    int pad = -1;             // the XInput slot last read
    ULONGLONG padRetryAt = 0;
    bool test = false;        // test mode: the pad is `dropkey`'s buttons
    WORD testButtons = 0;
    SHORT testLeft[2] = {};
    int testFrames = 0;
} g_drop;

constexpr float kDropReach = 120.f; // the preview (and the build camera on it) stays this close to the skater (m; was 15, then 60)
constexpr float kDropHoldDelay = 0.2f; // s LB/RB is held before it keeps rotating...
constexpr float kDropHoldRate = 12.f;  // ...this many 5-degree steps a second
constexpr float kDropMoveSpeed = 5.f;  // m/s, LS all the way
constexpr float kDropBoostAfter = 2.f; // s of LS before the preview starts to speed up...
constexpr float kDropBoostRamp = 3.f;  // ...reaching kDropBoostMax times its speed this long after
constexpr float kDropBoostMax = 4.f;   // (20 m/s); back to normal as soon as LS is let go
constexpr float kDropStepUp = 1.f; // with collision on, the preview won't climb more than this in one move (a wall)
constexpr float kDropSearchAbove = 1.2f; // its ground is searched down from this far over where it rests (m)
constexpr float kDropClear = 0.03f; // collision on: cutting into a dropped object is tested this much higher (resting on one isn't)
const CRGBA kDropRed(226, 75, 74, 255);
const char* const kAxisNames[] = {"Turn", "Tilt", "Roll"};

bool ReadDropPad(XINPUT_GAMEPAD& out) {
    DropMenu& d = g_drop;
    if (d.test) {
        out = XINPUT_GAMEPAD{};
        if (d.testFrames > 0) {
            out.wButtons = d.testButtons;
            out.sThumbLX = d.testLeft[0];
            out.sThumbLY = d.testLeft[1];
            d.testFrames--;
        }
        return true;
    }
    if (g_skate.active && g_session) {
        int c = g_api.controller(g_session);
        if (c >= 0) d.pad = c;
    }
    XINPUT_STATE s{};
    if (d.pad >= 0 && XInputGetState(static_cast<DWORD>(d.pad), &s) == ERROR_SUCCESS) {
        out = s.Gamepad;
        return true;
    }
    if (GetTickCount64() < d.padRetryAt) return false; // probing empty slots is slow
    d.padRetryAt = GetTickCount64() + 2000;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; i++) {
        if (XInputGetState(i, &s) == ERROR_SUCCESS) {
            d.pad = static_cast<int>(i);
            out = s.Gamepad;
            return true;
        }
    }
    d.pad = -1;
    return false;
}

void DropNote(const std::string& text, CRGBA colour = kGrove) {
    g_drop.note = text;
    g_drop.noteColour = colour;
    g_drop.noteUntil = GetTickCount64() + 2000;
}

void CloseDropMenu() {
    if (!g_drop.open) return;
    g_drop.open = false;
    g_dropper.HidePreview();
    if (g_session) g_api.suspend_input(g_session); // the B that closed it isn't a trick
}

// The map's ground under (x, y), searched down from fromZ, and the top of a
// dropped object there, searched down from stackDrop lower; NaN for none.
// (It used to search again from 40 m higher when it found nothing, and
// found roofs: no more.)
void DropFloor(float x, float y, float fromZ, float& ground, float& stack, float stackDrop = 0.f) {
    bool f = false;
    float g = CWorld::FindGroundZFor3DCoord(x, y, fromZ, &f, nullptr);
    ground = f ? g : NAN;
    float o = g_dropper.SurfaceBelow(x, y, fromZ - stackDrop, f ? g : fromZ - 60.f);
    stack = o > -1e8f && (!f || o > g) ? o : NAN;
}

bool g_dropFitTrace = false; // DropFitAt logs its ground search (the menu's first frame)

// How the preview sits at (x, y): the height its base rests at and the
// ground slope it follows there (in: the slope it follows now).
struct DropFit {
    float rest = 0.f;
    int slopePitch = 0, slopeRoll = 0;
    bool blocked = false; // something over kDropStepUp taller than where it rests stands under its base
};

// Collision on: tilted to the slope under it (a 3 x 3 grid of ground
// heights, on the 5-degree grid) and crammed down so its base meets the
// ground with no gap (drop_place::Rest over its base points; a tilted one
// on its low end), standing on dropped objects under it. Off: its base's
// middle on the ground under it, the slope left as it was. fromZ: where to
// search down from at its base's height; dropped objects only from
// stackDrop lower (collision on: only ones it is already over, so it
// doesn't climb them). False with no ground.
bool DropFitAt(float x, float y, float fromZ, float stackDrop, DropFit& fit) {
    DropMenu& d = g_drop;
    float ground, stack;
    if (!d.collide) {
        DropFloor(x, y, fromZ, ground, stack);
        float h = std::isfinite(stack) ? stack : ground;
        if (!std::isfinite(h)) return false;
        fit.rest = h;
        fit.blocked = false;
        return true;
    }
    const dropper::Kind& k = g_dropper.kinds[d.kind];
    CVector lo, hi;
    dropper::Dropper::StandBox(k, lo, hi);
    float yaw = static_cast<float>(d.yaw) * kPi / 180.f;
    CVector forward(-std::sin(yaw), std::cos(yaw), 0.f), right(std::cos(yaw), std::sin(yaw), 0.f);
    // The slope: medians of a grid at least 2 m across each way.
    drop_place::Grid grid;
    grid.spanRight = std::fmax(0.4f * (hi.x - lo.x), 1.f);
    grid.spanForward = std::fmax(0.4f * (hi.y - lo.y), 1.f);
    // Each searched from where the slope it follows now puts the ground
    // there, plus a little (a fixed 0.6 m per metre out reached overhang
    // roofs and tilted it 30 degrees).
    const float toRad = kPi / 180.f;
    float riseForward = std::tan(fit.slopePitch * toRad), riseRight = -std::tan(fit.slopeRoll * toRad);
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            float along = (r - 1) * grid.spanForward, across = (c - 1) * grid.spanRight;
            CVector p = CVector(x, y, 0.f) + right * across + forward * along;
            DropFloor(p.x, p.y, fromZ + riseForward * along + riseRight * across + 0.15f * std::hypot(along, across), ground, stack,
                      stackDrop);
            float h = std::isfinite(stack) ? stack : ground;
            grid.found[r][c] = std::isfinite(h);
            grid.h[r][c] = grid.found[r][c] ? h : 0.f;
        }
    }
    float rawPitch, rawRoll;
    drop_place::SlopeOf(grid, rawPitch, rawRoll);
    if (g_dropFitTrace) { // once, when the menu opens: what the preview's ground search saw
        char heights[200];
        snprintf(heights, sizeof heights, "%.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f", grid.h[0][0], grid.h[0][1], grid.h[0][2],
                 grid.h[1][0], grid.h[1][1], grid.h[1][2], grid.h[2][0], grid.h[2][1], grid.h[2][2]);
        Log("Dropper: preview at %.2f %.2f searched from z %.2f; slope grid (back/middle/front rows) %s -> pitch %.1f, roll %.1f", x, y,
            fromZ, heights, rawPitch, rawRoll);
    }
    fit.slopePitch = drop_place::FollowSlope(fit.slopePitch, rawPitch);
    fit.slopeRoll = drop_place::FollowSlope(fit.slopeRoll, rawRoll);
    // The base: which points touch (by the player's own tilt), then cram.
    const std::vector<CVector>& base = g_dropper.BasePoints(d.kind);
    dropper::Basis tiltOnly = g_dropper.Pose(d.kind, CVector(0.f, 0.f, 0.f), 0.f, static_cast<float>(d.pitch), static_cast<float>(d.roll));
    std::vector<float> tilted;
    for (const CVector& p : base) tilted.push_back(tiltOnly.Apply(p).z);
    std::vector<bool> touching = drop_place::Contacts(tilted);
    dropper::Basis pose = g_dropper.Pose(d.kind, CVector(x, y, 0.f), static_cast<float>(d.yaw),
                                         static_cast<float>(drop_place::Wrap(d.pitch + fit.slopePitch)),
                                         static_cast<float>(drop_place::Wrap(d.roll + fit.slopeRoll)));
    std::vector<float> onGround, onStack;
    for (size_t i = 0; i < base.size(); i++) {
        if (!touching[i]) continue;
        CVector w = pose.Apply(base[i]); // w.z: its height over the rest height
        DropFloor(w.x, w.y, fromZ + w.z, ground, stack, stackDrop);
        onGround.push_back(std::isfinite(ground) ? ground - w.z : NAN);
        onStack.push_back(std::isfinite(stack) ? stack - w.z : NAN);
    }
    if (!drop_place::Rest(onGround, onStack, fit.rest)) return false;
    fit.blocked = false;
    for (float g : onGround) fit.blocked |= std::isfinite(g) && g > fit.rest + kDropStepUp;
    return true;
}

// The build camera's pose this frame, following the preview.
void UpdateBuildCam(float dt, bool snap) {
    BuildCam& c = g_bcam;
    CVector target = g_dropper.Middle(g_drop.kind, g_drop.pose);
    c.target = snap ? target : c.target + (target - c.target) * std::fmin(1.f, dt * 10.f);
    float want = std::fmin(std::fmax(3.5f + 1.6f * g_dropper.KindRadius(g_drop.kind), 4.5f), 18.f);
    c.dist = snap ? want : c.dist + (want - c.dist) * std::fmin(1.f, dt * 4.f);
    CVector fwd(-std::sin(c.yaw), std::cos(c.yaw), 0.f);
    CVector pos = c.target - fwd * (c.dist * std::cos(c.pitch)) + CVector(0.f, 0.f, c.dist * std::sin(c.pitch));
    CColPoint cp{};
    CEntity* hit = nullptr;
    if (CWorld::ProcessLineOfSight(c.target, pos, cp, hit, true, false, false, false, false, false, false, false)) {
        pos = cp.m_vecPoint + Normalised(c.target - cp.m_vecPoint, CVector(0.f, 0.f, 1.f)) * 0.35f; // not through walls
    }
    c.pose = {pos, Normalised(c.target - pos, fwd), CVector(0.f, 0.f, 1.f), 70.f};
    c.have = true;
}

// Each frame (before skating steps): opens, runs and closes the menu.
void UpdateDropMenu(CPlayerPed* ped, bool engineReady) {
    DropMenu& d = g_drop;
    float dt = CTimer::ms_fTimeStep / 50.f;
    // The build camera fades in and out over a third of a second.
    g_bcam.weight = std::fmin(1.f, std::fmax(0.f, g_bcam.weight + (d.open ? dt : -dt) / 0.35f));
    if (d.groups.empty()) { // the groups, in objects.txt order
        for (int k = 0; k < static_cast<int>(g_dropper.kinds.size()); k++) {
            const std::string& g = g_dropper.kinds[k].group;
            auto it = std::find(d.groups.begin(), d.groups.end(), g);
            if (it == d.groups.end()) {
                d.groups.push_back(g);
                d.items.emplace_back();
                it = d.groups.end() - 1;
            }
            d.items[it - d.groups.begin()].push_back(k);
        }
        d.item.assign(d.groups.size(), 0);
    }
    // Skate mode only.
    bool allowed = ped && g_skate.active && ped == g_skate.ped && engineReady && g_dropper.Ready() && !d.groups.empty() &&
                   !FrontEndMenuManager.m_bMenuActive && !CCutsceneMgr::ms_running;
    XINPUT_GAMEPAD p{};
    bool havePad = ReadDropPad(p);
    WORD buttons = havePad ? p.wButtons : 0, pressed = buttons & ~d.buttons;
    d.buttons = buttons;
    bool lb = (buttons & XINPUT_GAMEPAD_LEFT_SHOULDER) != 0;
    d.hint = allowed && lb && !d.open && !g_aim.active; // aiming, LB fires
    if (!allowed) {
        CloseDropMenu();
        return;
    }
    const float* root = g_skate.pose.root;
    CVector skater(root[12], root[13], root[14]);
    bool opening = false;
    if (!d.open) {
        if (!lb || !(pressed & XINPUT_GAMEPAD_X) || g_aim.active) return;
        d.open = opening = true;
        d.lbReleased = false;
        d.clearRow = false;
        d.confirmUntil = 0;
        d.height = 0.f;
        d.pitch = d.roll = d.slopePitch = d.slopeRoll = 0;
        d.blocked = false;
        d.axis = 0;
        d.lbHeld = d.rbHeld = d.lbDue = d.rbDue = d.lsHeld = 0.f;
        // Ahead of the camera, a little to the right (the skater hid it).
        const CVector& view = TheCamera.m_mCameraMatrix.GetForward();
        float h = std::fabs(view.x) + std::fabs(view.y) > 0.01f ? std::atan2(-view.x, view.y) : ped->GetHeading();
        CVector fwd(-std::sin(h), std::cos(h), 0.f), right(std::cos(h), std::sin(h), 0.f);
        d.at = skater + fwd * 6.f + right * 2.5f;
        d.yaw = drop_place::Snap(h * 180.f / kPi); // the camera's heading, onto the grid
        g_bcam.yaw = h;
        g_bcam.pitch = 25.f * kPi / 180.f;
        if (g_session) g_api.suspend_input(g_session);
        Log("Dropper: menu opened (%zu placed), turn %d (camera heading %.1f degrees)", g_dropper.placed.size(), d.yaw, h * 180.f / kPi);
        pressed = 0; // the X that opened it
    }
    ULONGLONG now = GetTickCount64();
    if (!lb) d.lbReleased = true;
    // Picking: D-pad.
    int groups = static_cast<int>(d.groups.size());
    if (pressed & XINPUT_GAMEPAD_DPAD_RIGHT) d.group = (d.group + 1) % groups, d.clearRow = false;
    if (pressed & XINPUT_GAMEPAD_DPAD_LEFT) d.group = (d.group + groups - 1) % groups, d.clearRow = false;
    std::vector<int>& list = d.items[d.group];
    int& item = d.item[d.group];
    if (pressed & XINPUT_GAMEPAD_DPAD_DOWN) {
        if (d.clearRow) {
        } else if (item + 1 < static_cast<int>(list.size())) {
            item++;
        } else {
            d.clearRow = true;
        }
    }
    if (pressed & XINPUT_GAMEPAD_DPAD_UP) {
        if (d.clearRow) d.clearRow = false;
        else if (item > 0) item--;
    }
    if (!d.clearRow) d.confirmUntil = 0;
    d.kind = list[item];
    // Rotating: LB/RB about the axis BACK picks; R3 resets; L3 collision.
    int* angle = d.axis == 0 ? &d.yaw : d.axis == 1 ? &d.pitch : &d.roll;
    if (d.lbReleased && (pressed & XINPUT_GAMEPAD_LEFT_SHOULDER)) *angle = drop_place::Step(*angle, 1);
    if (pressed & XINPUT_GAMEPAD_RIGHT_SHOULDER) *angle = drop_place::Step(*angle, -1);
    // Held past kDropHoldDelay: kDropHoldRate more steps a second (on the grid).
    auto hold = [&](bool held, float& heldFor, float& due, int dir) {
        if (!held) {
            heldFor = due = 0.f;
            return;
        }
        heldFor += dt;
        if (heldFor < kDropHoldDelay) return;
        for (due += dt * kDropHoldRate; due >= 1.f; due -= 1.f) *angle = drop_place::Step(*angle, dir);
    };
    hold(lb && d.lbReleased, d.lbHeld, d.lbDue, 1);
    hold((buttons & XINPUT_GAMEPAD_RIGHT_SHOULDER) != 0, d.rbHeld, d.rbDue, -1);
    if (pressed & XINPUT_GAMEPAD_BACK) {
        d.axis = (d.axis + 1) % 3;
        DropNote(std::string("Rotate: ") + kAxisNames[d.axis]);
    }
    if (pressed & XINPUT_GAMEPAD_RIGHT_THUMB) {
        d.yaw = d.pitch = d.roll = 0; // facing north (true to the map's grid); it keeps following the slope
        d.height = 0.f;
        DropNote("Rotation reset: facing north");
    }
    if (pressed & XINPUT_GAMEPAD_LEFT_THUMB) {
        d.collide = !d.collide;
        DropNote(d.collide ? "Collision on" : "Collision off: goes through anything", d.collide ? kGrove : CRGBA(246, 182, 22, 255));
    }
    // The camera: RS swings it round the preview.
    auto axis = [](SHORT v) {
        float f = std::fmax(-1.f, v / 32767.f);
        return std::fabs(f) < 0.2f ? 0.f : (f - std::copysign(0.2f, f)) / 0.8f;
    };
    float lx = axis(p.sThumbLX), ly = axis(p.sThumbLY), rx = axis(p.sThumbRX), ry = axis(p.sThumbRY);
    g_bcam.yaw -= rx * 2.6f * dt;
    g_bcam.pitch = std::fmin(std::fmax(g_bcam.pitch - ry * 1.6f * dt, 8.f * kPi / 180.f), 80.f * kPi / 180.f);
    // Moving: LS, along the camera's view.
    CVector fwd(-std::sin(g_bcam.yaw), std::cos(g_bcam.yaw), 0.f), right(std::cos(g_bcam.yaw), std::sin(g_bcam.yaw), 0.f);
    // Pushed for over kDropBoostAfter it gains speed, up to kDropBoostMax
    // times, easing in; let go, it's back to normal speed.
    d.lsHeld = lx != 0.f || ly != 0.f ? d.lsHeld + dt : 0.f;
    float boost = std::fmin(std::fmax((d.lsHeld - kDropBoostAfter) / kDropBoostRamp, 0.f), 1.f);
    boost = 1.f + (kDropBoostMax - 1.f) * boost * boost * (3.f - 2.f * boost);
    CVector move = (fwd * ly + right * lx) * (kDropMoveSpeed * boost * dt);
    // Searching down from just over where it rests now (kDropSearchAbove:
    // a wall it hasn't climbed, or an overhang above it, stays out of it),
    // or over the skater's feet when it has no ground yet. 3 m over his feet
    // found the roof of the overhang outside the user's LV safehouse.
    float fromZ = opening || !d.ground ? skater.z + kDropSearchAbove : d.rest + kDropSearchAbove;
    CVector next = d.at + move;
    CVector off = next - skater;
    off.z = 0.f;
    if (off.Magnitude() > kDropReach) next = skater + off * (kDropReach / off.Magnitude()), next.z = d.at.z;
    g_dropper.Prepare(g_api, d.kind); // its collision gives its base points
    // Collision on: a dropped object is ground only where it's under the
    // base as it is now (plus 5 cm): one it's lowered onto (RT, move over,
    // LT), never one it runs into (it climbed their ramps: user 2026-10-09).
    bool settled = !opening && d.ground && d.collide;
    float stackDrop = settled ? kDropSearchAbove - d.height - 0.05f : 0.f;
    auto fitAt = [&](float x, float y, DropFit& fit) {
        fit.slopePitch = d.slopePitch;
        fit.slopeRoll = d.slopeRoll;
        return DropFitAt(x, y, fromZ, stackDrop, fit);
    };
    // Raised (RT) and coming to rest higher (lowered onto an object, rising
    // ground): it stays put in the air rather than jumping up.
    auto heightAt = [&](const DropFit& fit) { return settled ? std::fmax(d.height - std::fmax(fit.rest - d.rest, 0.f), 0.f) : d.height; };
    // Cutting into a dropped object (tested kDropClear higher: resting on
    // one, or the ground under it, isn't).
    auto cuts = [&](float x, float y, const DropFit& fit) {
        dropper::Basis b = g_dropper.Pose(d.kind, CVector(x, y, fit.rest + heightAt(fit) + kDropClear), static_cast<float>(d.yaw),
                                          static_cast<float>(drop_place::Wrap(d.pitch + fit.slopePitch)),
                                          static_cast<float>(drop_place::Wrap(d.roll + fit.slopeRoll)));
        return g_dropper.Overlaps(d.kind, b);
    };
    DropFit here;
    here.rest = d.rest, here.slopePitch = d.slopePitch, here.slopeRoll = d.slopeRoll, here.blocked = d.blocked;
    // Turned or swapped into one (a rail picked where a pad was just
    // dropped): free to move out, and it may stand on top of it again.
    bool inside = settled && cuts(d.at.x, d.at.y, here);
    if (inside) stackDrop = 0.f;
    // A wall: it would climb more than kDropStepUp, something that tall
    // would stand under its base where nothing did, or it would cut into a
    // dropped object.
    auto walled = [&](float x, float y, const DropFit& fit) {
        return fit.rest - (d.rest + d.height) > kDropStepUp || (fit.blocked && !d.blocked) || (!inside && cuts(x, y, fit));
    };
    DropFit fit;
    g_dropFitTrace = opening;
    bool found = fitAt(next.x, next.y, fit);
    if (!found && (opening || !d.ground)) {
        // Nothing under it from over his feet: the ground there is higher
        // (a hill up ahead). Once more, allowing up to 30 degrees of hill.
        fromZ += 0.6f * std::hypot(next.x - skater.x, next.y - skater.y);
        found = fitAt(next.x, next.y, fit);
    }
    g_dropFitTrace = false;
    if (opening) Log("Dropper: opened resting at z %.2f (%s), slope %d %d", fit.rest, found ? "ground found" : "no ground", fit.slopePitch, fit.slopeRoll);
    CVector from = d.at, step = next - d.at;
    // Fast (boosted) moves are checked every 10 cm too: a rail can't jump
    // through a thin object between two frames.
    float limit = 1.f;
    if (settled && found && !inside) {
        int n = static_cast<int>(std::ceil(step.Magnitude() / 0.1f));
        for (int k = 1; k < n && limit == 1.f; k++) {
            CVector p = from + step * (static_cast<float>(k) / n);
            if (cuts(p.x, p.y, fit)) limit = static_cast<float>(k) / n;
        }
    }
    if (settled && found && (limit < 1.f || walled(next.x, next.y, fit))) {
        // Up against it: as far along the move as is free (flush, to a few
        // mm); already flush, slide along it if one direction is free, else stay.
        float lo = 0.f, hi = limit;
        DropFit best, f2;
        for (int i = 0; i < 7; i++) {
            float t = 0.5f * (lo + hi);
            CVector p = from + step * t;
            if (fitAt(p.x, p.y, f2) && !walled(p.x, p.y, f2)) lo = t, best = f2;
            else hi = t;
        }
        if (lo * step.Magnitude() > 0.005f) next = from + step * lo, fit = best;
        else if (fitAt(next.x, d.at.y, f2) && !walled(next.x, d.at.y, f2)) next.y = d.at.y, fit = f2;
        else if (fitAt(d.at.x, next.y, f2) && !walled(d.at.x, next.y, f2)) next.x = d.at.x, fit = f2;
        else next = d.at, found = fitAt(d.at.x, d.at.y, fit);
    }
    d.at = next;
    if (found) {
        d.height = heightAt(fit);
        d.rest = fit.rest;
        d.slopePitch = fit.slopePitch;
        d.slopeRoll = fit.slopeRoll;
        d.blocked = fit.blocked;
    } else {
        d.rest = skater.z - 1.f;
    }
    d.ground = found;
    d.height += (p.bRightTrigger - p.bLeftTrigger) / 255.f * 1.5f * dt;
    d.height = std::fmin(std::fmax(d.height, d.collide ? 0.f : -3.f), 6.f);
    // Every angle on the 5-degree grid: the player's plus the followed slope.
    int pitch = drop_place::Wrap(d.pitch + d.slopePitch), roll = drop_place::Wrap(d.roll + d.slopeRoll);
    d.pose = g_dropper.Pose(d.kind, CVector(d.at.x, d.at.y, d.rest + d.height), static_cast<float>(d.yaw), static_cast<float>(pitch),
                            static_cast<float>(roll));
    g_dropper.ShowPreview(g_api, d.kind, d.pose);
    if (d.test && d.testFrames == 0 && (d.testLeft[0] || d.testLeft[1])) { // a test's stick hold ended: where it got to
        d.testLeft[0] = d.testLeft[1] = 0;
        dropper::Basis lifted = d.pose;
        lifted.pos.z += kDropClear;
        Log("Dropper: test move ended at %.2f %.2f, resting at z %.2f + %.2f (%s)", d.at.x, d.at.y, d.rest, d.height,
            g_dropper.Overlaps(d.kind, lifted) ? "CUTS INTO A DROPPED OBJECT" : "clear of dropped objects");
    }
    UpdateBuildCam(dt, opening);
    // Acting: A, X, Y, B.
    if (pressed & XINPUT_GAMEPAD_A) {
        if (d.clearRow) {
            if (g_dropper.placed.empty()) {
                DropNote("Nothing to clear");
            } else if (now < d.confirmUntil) {
                g_dropper.Clear(g_api, "the menu");
                d.confirmUntil = 0;
                DropNote("All objects cleared");
            } else {
                d.confirmUntil = now + 3000;
            }
        } else if (g_dropper.Full()) {
            DropNote("Full: remove one first", kDropRed);
        } else if (!d.ground) {
            DropNote("No ground here", kDropRed);
        } else if (d.collide && [&] {
                       DropFit now;
                       now.rest = d.rest, now.slopePitch = d.slopePitch, now.slopeRoll = d.slopeRoll;
                       return cuts(d.at.x, d.at.y, now);
                   }()) {
            DropNote("It's inside another object (L3: collision off)", kDropRed);
        } else if (g_dropper.Place(g_api, d.kind, d.pose)) {
            DropNote("Dropped");
            bool grid = drop_place::OnGrid(d.yaw) && drop_place::OnGrid(pitch) && drop_place::OnGrid(roll);
            Log("Dropper: turn %d, tilt %d, roll %d degrees (yours %d %d, the slope's %d %d)%s", d.yaw, pitch, roll, d.pitch, d.roll,
                d.slopePitch, d.slopeRoll, grid ? "" : " OFF THE 5-DEGREE GRID");
        } else {
            DropNote("Couldn't drop it", kDropRed);
        }
    }
    if (pressed & XINPUT_GAMEPAD_X) {
        int i = g_dropper.Nearest(g_dropper.Middle(d.kind, d.pose), 3.f);
        if (i >= 0) {
            g_dropper.Remove(g_api, static_cast<size_t>(i));
            DropNote("Removed");
        } else {
            DropNote("Nothing here to remove", kDropRed);
        }
    }
    if ((pressed & XINPUT_GAMEPAD_Y) && !g_dropper.placed.empty()) {
        g_dropper.Remove(g_api, g_dropper.placed.size() - 1);
        DropNote("Undone");
    }
    if (pressed & XINPUT_GAMEPAD_B) {
        CloseDropMenu();
        Log("Dropper: menu closed (%zu placed)", g_dropper.placed.size());
    }
}

// The preview's outline: its box's 12 edges on screen.
void DrawDropOutline(CRGBA colour, float u) {
    const DropMenu& d = g_drop;
    if (d.kind < 0) return;
    const dropper::Kind& k = g_dropper.kinds[d.kind];
    RwV3d screen[8];
    bool seen[8];
    for (int i = 0; i < 8; i++) {
        CVector w = d.pose.Apply(dropper::Dropper::Corner(k, i));
        RwV3d in{w.x, w.y, w.z};
        float sw, sh;
        seen[i] = CSprite::CalcScreenCoors(in, &screen[i], &sw, &sh, false, false) && screen[i].z > 1.f;
    }
    float t = 1.2f * u;
    for (int a = 0; a < 8; a++) {
        for (int bit = 1; bit < 8; bit <<= 1) {
            int b = a | bit;
            if (b == a || !seen[a] || !seen[b]) continue;
            float dx = screen[b].x - screen[a].x, dy = screen[b].y - screen[a].y, len = std::sqrt(dx * dx + dy * dy);
            if (len < 1.f) continue;
            float nx = -dy / len * t, ny = dx / len * t;
            CSprite2d::Draw2DPolygon(screen[a].x + nx, screen[a].y + ny, screen[a].x - nx, screen[a].y - ny, screen[b].x + nx,
                                     screen[b].y + ny, screen[b].x - nx, screen[b].y - ny, colour);
        }
    }
}

// The menu (or, LB held while skating, its hint above the D-pad HUD).
void DrawDropMenu() {
    const DropMenu& d = g_drop;
    if ((!d.open && !d.hint) || FrontEndMenuManager.m_bMenuActive || TheCamera.m_bWideScreenOn || CCutsceneMgr::ms_running) return;
    float W = SCREEN_WIDTH, H = SCREEN_HEIGHT, u = H / 448.f;
    const float ks = 1.f / buttons::HudTextScale(); // the menu keeps its size; only the help box follows GTA's
    const CRGBA white(255, 255, 255, 240);
    if (!d.open) { // above the D-pad HUD's top arm and its label (DrawMarkerMenu)
        float mu = u * 0.8f, cy = H - 75.f * u, cell = 26.f * mu, gap = 3.f * mu;
        float y = cy - (cell + gap) - cell * 0.5f - 40.f * mu, wide = 0.f;
        const std::string hint = "{X} Object dropper";
        buttons::Rich(hint, 0.f, 0.f, 0.75f * ks, u, white, W, false, &wide);
        buttons::Rich(hint, W - 80.f * u - wide * 0.5f, y, 0.75f * ks, u, white, W, true);
        CFont::DrawFonts();
        return;
    }
    bool ok = d.ground && !g_dropper.Full();
    DrawDropOutline(ok ? kGrove : kDropRed, u);
    // GTA's help box font for the panel's lines (buttons.h).
    auto T = [&](float x, float y, float size, const std::string& s, CRGBA c, eFontAlignment align) { buttons::HelpText(x, y, size * ks, u, s, c, align); };
    // The panel, top left (below GTA's help box).
    float x0 = 18.f * u, y0 = 100.f * u, pw = 176.f * u, rowH = 13.f * u;
    int rows = 5;
    float ph = 26.f * u + 16.f * u + rows * rowH + 12.f * u + 18.f * u + 28.f * u;
    Box(x0, y0, x0 + pw, y0 + ph, CRGBA(6, 20, 9, 200));
    Box(x0, y0, x0 + pw, y0 + 1.f * u, kGroveDark);
    Text(x0 + 8.f * u, y0 + 6.f * u, 0.8f, "OBJECT DROPPER", kGrove, ALIGN_LEFT, FONT_MENU, u);
    float y = y0 + 26.f * u, tabW = (pw - 16.f * u - 3.f * u * (d.groups.size() - 1)) / d.groups.size();
    for (size_t g = 0; g < d.groups.size(); g++) {
        float tx = x0 + 8.f * u + g * (tabW + 3.f * u);
        bool on = static_cast<int>(g) == d.group;
        Box(tx, y, tx + tabW, y + 13.f * u, on ? kGrove : CRGBA(255, 255, 255, 30));
        T(tx + tabW * 0.5f, y + 2.5f * u, 0.45f, d.groups[g], on ? CRGBA(6, 33, 12, 255) : CRGBA(207, 216, 207, 255), ALIGN_CENTER);
    }
    y += 16.f * u;
    const std::vector<int>& list = d.items[d.group];
    int item = d.item[d.group], count = static_cast<int>(list.size());
    int first = std::max(0, std::min(item - 2, count - rows));
    for (int r = 0; r < rows && first + r < count; r++) {
        int i = first + r;
        bool on = i == item && !d.clearRow;
        if (on) {
            Box(x0 + 8.f * u, y, x0 + pw - 8.f * u, y + rowH - 1.f * u, CRGBA(kGrove.r, kGrove.g, kGrove.b, 70));
            Box(x0 + 8.f * u, y, x0 + 10.f * u, y + rowH - 1.f * u, kGrove);
        }
        T(x0 + 14.f * u, y + 1.f * u, 0.6f, g_dropper.kinds[list[i]].label, on ? CRGBA(255, 255, 255, 255) : CRGBA(222, 232, 222, 235), ALIGN_LEFT);
        y += rowH;
    }
    y += rowH * std::max(0, rows - count);
    if (count > rows) T(x0 + 14.f * u, y, 0.5f, std::to_string(item + 1) + " of " + std::to_string(count), CRGBA(143, 169, 151, 255), ALIGN_LEFT);
    y += 12.f * u;
    Box(x0 + 8.f * u, y, x0 + pw - 8.f * u, y + 1.f * u, kGroveDark);
    y += 4.f * u;
    if (d.clearRow) {
        Box(x0 + 8.f * u, y, x0 + pw - 8.f * u, y + rowH, CRGBA(kGrove.r, kGrove.g, kGrove.b, 70));
        Box(x0 + 8.f * u, y, x0 + 10.f * u, y + rowH, kGrove);
    }
    bool confirm = d.clearRow && GetTickCount64() < d.confirmUntil;
    if (confirm) buttons::Rich("{A} again: clear all", x0 + 14.f * u, y - 1.f * u, 0.6f * ks, u, kDropRed, pw, true);
    else T(x0 + 14.f * u, y + 1.f * u, 0.6f, "Clear all objects", CRGBA(232, 239, 232, 255), ALIGN_LEFT);
    T(x0 + pw - 12.f * u, y + 1.f * u, 0.6f, std::to_string(g_dropper.placed.size()) + "/" + std::to_string(dropper::kMaxObjects),
         g_dropper.Full() ? kDropRed : kGrove, ALIGN_RIGHT);
    y += 16.f * u;
    T(x0 + 14.f * u, y, 0.55f, std::string("Collision ") + (d.collide ? "on" : "off") + "   Rotate: " + kAxisNames[d.axis],
         d.collide ? CRGBA(143, 169, 151, 255) : CRGBA(246, 182, 22, 255), ALIGN_LEFT);
    y += 12.f * u;
    if (GetTickCount64() < d.noteUntil) T(x0 + 14.f * u, y, 0.6f, d.note, d.noteColour, ALIGN_LEFT);
    CFont::DrawFonts(); // GTA's text buffer is small: later labels came out faint
    // The controls, right side (the D-pad HUD is hidden while it's open).
    const std::string rowsText[] = {
        "{UP} {DOWN} Object",
        "{LEFT} {RIGHT} Group",
        "{A} Drop",
        "{X} Remove nearest",
        "{Y} Undo",
        "{LS} Move",
        "{RS} Camera",
        "{LB} {RB} Rotate",
        std::string("{BACK} Axis: ") + kAxisNames[d.axis],
        "{LT} {RT} Lower / raise",
        std::string("{L3} Collision: ") + (d.collide ? "on" : "off"),
        "{R3} Reset rotation",
        "{B} Close",
    };
    float cw = 138.f * u, cx0 = W - cw - 18.f * u, cy0 = 132.f * u, line = 13.6f * u;
    Box(cx0, cy0, cx0 + cw, cy0 + 18.f * u + line * std::size(rowsText), CRGBA(6, 20, 9, 190));
    Box(cx0, cy0, cx0 + cw, cy0 + 1.f * u, kGroveDark);
    Text(cx0 + 8.f * u, cy0 + 4.f * u, 0.6f, "CONTROLS", kGrove, ALIGN_LEFT, FONT_MENU, u);
    float ry = cy0 + 18.f * u;
    for (const std::string& r : rowsText) {
        buttons::Rich(r, cx0 + 8.f * u, ry, 0.6f * ks, u, white, cw, true);
        ry += line;
        CFont::DrawFonts();
    }
}

// The mod's help box (Message), where and like GTA's: a dark box top left,
// fading in and out, with button icons in the text.
void DrawToast() {
    const Toast& t = g_toast;
    ULONGLONG now = GetTickCount64();
    if (t.text.empty() || now >= t.until || FrontEndMenuManager.m_bMenuActive || CCutsceneMgr::ms_running) return;
    float u = SCREEN_HEIGHT / 448.f;
    float fade = std::fmin(1.f, std::fmin((now - t.shownAt) / 200.f, (t.until - now) / 300.f));
    auto a = [&](int v) { return static_cast<unsigned char>(v * fade); };
    float x0 = 22.f * u, y0 = 20.f * u, w = 154.f * u, pad = 5.f * u, size = 1.1f; // GTA's help text size
    float h = buttons::Rich(t.text, 0.f, 0.f, size, u, CRGBA(255, 255, 255, 255), w - 2.f * pad, false);
    Box(x0, y0, x0 + w, y0 + h + 2.f * pad, CRGBA(0, 0, 0, a(175)));
    buttons::Rich(t.text, x0 + pad, y0 + pad, size, u, CRGBA(225, 225, 225, a(255)), w - 2.f * pad, true, nullptr, a(255));
    CFont::DrawFonts();
}

// Skate 3's own X-ray bones (user 2026-10-11: "Take the bone textures from
// Skate 3. Fit them nice and make it look like Skate 3"): its "dem_bones"
// skeleton, made by Setup from the player's game (skate-objects:
// xray\skeleton.skxr, format in tools/skate_objects.cpp). Each vertex sits on
// a body segment (SA bone to SA bone) as a share of its length plus metres
// forward and to the side of it, so the bones stretch to CJ's proportions
// and end at his joints. Drawn over him (no depth test: they're inside him),
// back to front, translucent, with Skate's bone texture. Without the file
// the X-ray draws plain lines.
struct XraySeg {
    uint8_t sa, saTo, saParent, ref; // SA bone, end bone (0: none, `a` in metres along parent -> bone), parent, 0 forward / 1 up
};
struct XrayVert {
    uint8_t seg, pad[3];
    float a, f, s, na, nf, ns, u, v;
};
static_assert(sizeof(XrayVert) == 36, "skeleton.skxr vertex");
struct XrayDrawVertex {
    float x, y, z, rhw;
    D3DCOLOR colour;
    float u, v;
};
constexpr DWORD kXrayFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

struct XrayModel {
    bool loaded = false, textureTried = false, refsLogged = false;
    std::vector<XraySeg> segs;
    std::vector<XrayVert> verts;      // all pieces
    std::vector<int8_t> boneOf;       // per vertex: its kHomBones entry
    std::vector<uint16_t> indices;    // all pieces' triangles
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
    IDirect3DTexture9* texture = nullptr; // managed: survives device resets
    // each frame
    std::vector<XrayDrawVertex> drawn;
    std::vector<float> depth;
    std::vector<std::pair<float, uint32_t>> order; // triangles back to front
    std::vector<uint16_t> sorted;
} g_xrayModel;
IDirect3DStateBlock9* g_xrayStates = nullptr;

void LoadXray(const std::wstring& objectsDir) {
    std::wstring path = objectsDir + L"\\xray\\skeleton.skxr";
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        Log("Hall of Meat: no X-ray skeleton (%s; Setup makes it): plain bones drawn", Utf8(path).c_str());
        return;
    }
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(file)), {});
    size_t at = 0;
    auto take = [&](void* out, size_t n) {
        if (at + n > b.size()) return false;
        memcpy(out, b.data() + at, n);
        at += n;
        return true;
    };
    XrayModel& x = g_xrayModel;
    char magic[8];
    uint32_t segs = 0, pieces = 0;
    auto bad = [&](const char* why) { Log("Hall of Meat: X-ray skeleton %s: %s; plain bones drawn", Utf8(path).c_str(), why); };
    if (!take(magic, 8) || memcmp(magic, "SKXRAY01", 8) != 0 || !take(&segs, 4) || segs == 0 || segs > 32) return bad("not a skeleton file");
    x.segs.resize(segs);
    if (!take(x.segs.data(), segs * sizeof(XraySeg))) return bad("cut short");
    if (!take(&pieces, 4) || pieces > 64) return bad("cut short");
    int unknown = 0;
    for (uint32_t p = 0; p < pieces; p++) {
        char name[17] = {};
        uint32_t nv = 0, ni = 0;
        if (!take(name, 16) || !take(&nv, 4) || !take(&ni, 4) || ni % 3) return bad("cut short");
        size_t first = x.verts.size();
        if (first + nv > 65535) return bad("too many vertices");
        x.verts.resize(first + nv);
        if (!take(&x.verts[first], nv * sizeof(XrayVert))) return bad("cut short");
        int bone = -1;
        for (int k = 0; k < kHomCount; k++)
            if (strcmp(kHomBones[k].piece, name) == 0) bone = k;
        if (bone < 0) unknown++, Log("Hall of Meat: X-ray piece %s isn't one of ours (drawn untouched)", name);
        x.boneOf.resize(first + nv, static_cast<int8_t>(bone));
        for (uint32_t i = 0; i < ni; i++) {
            uint16_t index = 0;
            if (!take(&index, 2) || index >= nv) return bad("bad triangles");
            x.indices.push_back(static_cast<uint16_t>(first + index));
        }
        at = (at + 3) & ~size_t(3);
    }
    for (const XrayVert& v : x.verts)
        if (v.seg >= segs) return bad("a vertex on no segment");
    if (!take(&x.width, 4) || !take(&x.height, 4) || x.width == 0 || x.height == 0 || x.width > 4096 || x.height > 4096) return bad("no texture");
    x.rgba.resize(size_t(x.width) * x.height * 4);
    if (!take(x.rgba.data(), x.rgba.size())) return bad("texture cut short");
    x.loaded = true;
    Log("Hall of Meat: Skate 3's X-ray skeleton: %u bones, %zu vertices, %zu triangles, texture %ux%u%s", pieces, x.verts.size(),
        x.indices.size() / 3, x.width, x.height, unknown ? " (some pieces unknown)" : "");
}

void SetXrayStates(IDirect3DDevice9* device) {
    device->SetVertexShader(nullptr);
    device->SetPixelShader(nullptr);
    device->SetFVF(kXrayFvf);
    device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetRenderState(D3DRS_LIGHTING, FALSE);
    device->SetRenderState(D3DRS_FOGENABLE, FALSE);
    device->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    device->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
    device->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
    device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
}

// As BoardStates: made once, captures RenderWare's values each draw and puts them back.
IDirect3DStateBlock9* XrayStates(IDirect3DDevice9* device) {
    if (g_xrayStates) return g_xrayStates;
    if (FAILED(device->BeginStateBlock())) return nullptr;
    SetXrayStates(device);
    device->SetTexture(0, nullptr);
    device->SetStreamSource(0, nullptr, 0, 0);
    device->SetIndices(nullptr);
    if (FAILED(device->EndStateBlock(&g_xrayStates))) g_xrayStates = nullptr;
    return g_xrayStates;
}

void ReleaseXrayStates() {
    if (g_xrayStates) g_xrayStates->Release();
    g_xrayStates = nullptr;
}

// Skate's bones on CJ's pose (HomTrack's copy of his bones this frame), each
// coloured by its worst hit; false when it can't be drawn (lines then).
bool DrawXrayBones(float fade) {
    XrayModel& x = g_xrayModel;
    auto* device = static_cast<IDirect3DDevice9*>(GetD3DDevice());
    if (!x.loaded || !device) return false;
    if (!x.textureTried) {
        x.textureTried = true;
        x.texture = RgbaTexture(device, x.width, x.height, x.rgba.data());
        if (!x.texture) Log("Hall of Meat: the X-ray texture could not be made; bones drawn plain");
    }
    // The body's forward and up in his bind pose (skin space), as the
    // converter took Skate's: up = head - pelvis, forward = up x (right shoulder - left).
    for (int id : {1, 8, 22, 32})
        if (!g_haveBindBone[id] || !g_hom.haveJoint[id]) return false;
    CVector bindUp = Normalised(g_bindBone[8][3] - g_bindBone[1][3], CVector(0.f, 0.f, 1.f));
    CVector bindFwd = Normalised(Cross(bindUp, g_bindBone[22][3] - g_bindBone[32][3]), CVector(0.f, 1.f, 0.f));
    if (!x.refsLogged) { // his joints at rest in the body's frame (right, up, forward from the pelvis), against Skate's
        x.refsLogged = true;
        CVector bindRight = Cross(bindFwd, bindUp);
        std::string line;
        for (int id : {1, 2, 3, 4, 5, 6, 7, 8, 21, 22, 23, 24, 25, 41, 42, 43, 44, 51, 52, 53, 54}) {
            if (!g_haveBindBone[id]) continue;
            CVector d = g_bindBone[id][3] - g_bindBone[1][3];
            char cell[64];
            snprintf(cell, sizeof cell, " %d(%.3f %.3f %.3f)", id, Dot(d, bindRight), Dot(d, bindUp), Dot(d, bindFwd));
            line += cell;
        }
        Log("Hall of Meat: his joints at rest (right, up, forward from the pelvis):%s", line.c_str());
    }
    if (!g_haveBindBone[5] || !g_hom.haveJoint[5]) return false;
    // A way (or, with `point`, a place) in his bind pose, carried by bone `id` as he's posed now.
    auto carried = [](int id, const CVector& skin, bool point) {
        const CVector* bind = g_bindBone[id];
        CVector d = point ? skin - bind[3] : skin;
        float lx = Dot(d, bind[0]), ly = Dot(d, bind[1]), lz = Dot(d, bind[2]);
        const RwMatrix& w = g_hom.joint[id];
        CVector out = CVector(w.right.x, w.right.y, w.right.z) * lx + CVector(w.up.x, w.up.y, w.up.z) * ly + CVector(w.at.x, w.at.y, w.at.z) * lz;
        return point ? out + CVector(w.pos.x, w.pos.y, w.pos.z) : out;
    };
    // The head: SA's head bone (8) sits 1.2 cm over its neck bone (5), so
    // the line between them (the skull's "along") tipped 50 deg forward; Skate's
    // head joint is 9.8 cm over its neck, 2.8 forward. The skull goes upright
    // as Skate's (its neck-to-head way, riding on bone 8), from a point 1.3 cm
    // over his neck and 0.8 forward, at 0.9 size (photos: at Skate's 9.8 cm it
    // sat 8 cm over his head and a little bigger than it); the neck bones
    // keep Skate's length along the same way, riding on bone 5, up into it.
    CVector skateNeckToHead = bindUp * 0.098f + bindFwd * 0.028f;
    CVector headAt = carried(8, g_bindBone[5][3] + bindUp * 0.013f + bindFwd * 0.008f, true);
    CVector headWay = Normalised(carried(8, skateNeckToHead, false), CVector(0.f, 0.f, 1.f));
    CVector neckWay = Normalised(carried(5, skateNeckToHead, false), CVector(0.f, 0.f, 1.f));
    constexpr float kSkullSize = 0.9f, kSkateNeck = 0.102f;
    auto pos = [&](int id) { const RwV3d& p = g_hom.joint[id].pos; return id == 8 ? headAt : CVector(p.x, p.y, p.z); };
    struct Frame {
        CVector o, a, f, s;
        float length = 1.f, size = 1.f;
    };
    Frame fr[32];
    for (size_t i = 0; i < x.segs.size(); i++) {
        const XraySeg& g = x.segs[i];
        int from = g.sa, to = g.saTo, parent = g.saParent;
        if (from >= 64 || to >= 64 || parent >= 64 || !g_hom.haveJoint[from] || !g_haveBindBone[from] ||
            (to && !g_hom.haveJoint[to]) || (!to && !g_hom.haveJoint[parent]))
            return false;
        Frame& f = fr[i];
        f.o = pos(from);
        if (from == 5) {
            f.a = neckWay, f.length = kSkateNeck;
        } else if (to) {
            CVector d = pos(to) - f.o;
            f.length = d.Magnitude();
            f.a = Normalised(d, CVector(0.f, 0.f, 1.f));
        } else if (from == 8) {
            f.a = headWay, f.size = kSkullSize;
        } else {
            f.a = Normalised(f.o - pos(parent), CVector(0.f, 0.f, 1.f));
        }
        // The reference way rides on the bone: bind-local, then as he's posed now.
        CVector now = carried(from, g.ref ? bindUp : bindFwd, false);
        f.f = Normalised(now - f.a * Dot(now, f.a), Normalised(Cross(f.a, CVector(0.f, 0.f, 1.f)), CVector(1.f, 0.f, 0.f)));
        f.s = Cross(f.a, f.f);
    }
    // Every vertex on his bones, on screen.
    const CCam& cam = TheCamera.m_aCams[TheCamera.m_nActiveCam];
    CVector toCamera = Normalised(cam.m_vecFront * -1.f, CVector(0.f, 0.f, 1.f));
    size_t n = x.verts.size();
    x.drawn.resize(n);
    x.depth.resize(n);
    for (size_t i = 0; i < n; i++) {
        int hitBone = x.boneOf[i];
        if (hitBone < 0 || g_hom.worst[hitBone] < kHomHit) { // not drawn (only hit bones are): not placed either
            x.depth[i] = -1.f;
            continue;
        }
        const XrayVert& v = x.verts[i];
        const Frame& f = fr[v.seg];
        CVector p = f.o + (f.a * (v.a * f.length) + f.f * v.f + f.s * v.s) * f.size;
        CVector normal = f.a * v.na + f.f * v.nf + f.s * v.ns;
        RwV3d in{p.x, p.y, p.z}, out{};
        float sw = 0.f, sh = 0.f;
        if (!CSprite::CalcScreenCoors(in, &out, &sw, &sh, false)) {
            x.depth[i] = -1.f; // behind the camera: its triangles aren't drawn
            continue;
        }
        x.depth[i] = out.z;
        int bone = x.boneOf[i];
        float worst = bone >= 0 ? g_hom.worst[bone] : 0.f;
        // Hard hits bright white, breaks red (untouched bones aren't drawn).
        float r = 70.f, gg = 105.f, bb = 150.f, alpha = 85.f;
        if (worst >= kHomBreak) r = 255.f, gg = 52.f, bb = 40.f, alpha = 245.f;
        else if (worst >= kHomHit) r = 255.f, gg = 255.f, bb = 255.f, alpha = 245.f;
        float light = 0.5f + 0.5f * std::fabs(Dot(Normalised(normal, toCamera), toCamera));
        auto c = [&](float k) { return static_cast<DWORD>(std::fmin(255.f, k * light)); };
        x.drawn[i] = {out.x, out.y, 0.5f, 1.f / std::fmax(out.z, 0.01f), D3DCOLOR_ARGB(static_cast<DWORD>(alpha * fade), c(r), c(gg), c(bb)), v.u, v.v};
    }
    // Triangles back to front (they overlap: the ribs over the spine).
    x.order.clear();
    for (size_t t = 0; t + 2 < x.indices.size(); t += 3) {
        // Only the bones this bail hit are shown (user 2026-10-11: untouched
        // ones drawn too looked as if every bone popped up).
        int bone = x.boneOf[x.indices[t]];
        if (bone < 0 || g_hom.worst[bone] < kHomHit) continue;
        float d0 = x.depth[x.indices[t]], d1 = x.depth[x.indices[t + 1]], d2 = x.depth[x.indices[t + 2]];
        if (d0 < 0.f || d1 < 0.f || d2 < 0.f) continue;
        x.order.push_back({d0 + d1 + d2, static_cast<uint32_t>(t)});
    }
    if (x.order.empty()) return true;
    std::sort(x.order.begin(), x.order.end(), [](const auto& l, const auto& r) { return l.first > r.first; });
    x.sorted.clear();
    for (const auto& o : x.order) x.sorted.insert(x.sorted.end(), x.indices.begin() + o.second, x.indices.begin() + o.second + 3);
    IDirect3DStateBlock9* saved = XrayStates(device);
    if (!saved || FAILED(saved->Capture())) return false;
    SetXrayStates(device);
    {   // The screen darkened, X-ray blue (GTA's DrawRect didn't show here).
        D3DCOLOR shade = D3DCOLOR_ARGB(static_cast<DWORD>(130.f * fade), 0, 8, 26);
        float w = SCREEN_WIDTH, h = SCREEN_HEIGHT;
        XrayDrawVertex quad[4] = {{0.f, 0.f, 0.5f, 1.f, shade, 0.f, 0.f}, {w, 0.f, 0.5f, 1.f, shade, 0.f, 0.f},
                                  {0.f, h, 0.5f, 1.f, shade, 0.f, 0.f}, {w, h, 0.5f, 1.f, shade, 0.f, 0.f}};
        device->SetTexture(0, nullptr);
        device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
        device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(XrayDrawVertex));
        device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    }
    device->SetTexture(0, x.texture);
    if (!x.texture) device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    device->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, static_cast<UINT>(n), static_cast<UINT>(x.sorted.size() / 3), x.sorted.data(),
                                   D3DFMT_INDEX16, x.drawn.data(), sizeof(XrayDrawVertex));
    saved->Apply();
    return true;
}

// Hall of Meat's slow motion (GTA's clock: the Skate engine steps by it, so
// the ragdoll slows too) and X-ray: the screen darkened and his skeleton
// drawn over him, each bone by its worst hit this bail (red broken, white a
// hard hit, faint untouched), from the first break until the bail ends.
void DrawXray() {
    ULONGLONG now = GetTickCount64();
    if (g_hom.slowing) {
        ULONGLONG e = now - g_hom.slowFrom;
        if (e < kHomSlowMs) {
            CTimer::ms_fTimeScale = g_hom.savedScale * kHomSlowScale;
        } else if (e < kHomSlowMs + kHomEaseMs) {
            float t = static_cast<float>(e - kHomSlowMs) / kHomEaseMs;
            CTimer::ms_fTimeScale = g_hom.savedScale * (kHomSlowScale + (1.f - kHomSlowScale) * t * t * (3.f - 2.f * t));
        } else {
            HomRestoreTime();
        }
    }
    if (g_xrayTestShow && g_skate.active) { // tests (env SK_XRAY_SHOW 1): held on, with every kind of bone
        g_hom.xrayFrom = now - 1000;
        if (!g_hom.inBail)
            for (int k = 0; k < kHomCount; k++) g_hom.worst[k] = k % 3 == 0 ? kHomBreak : k % 3 == 1 ? kHomHit : 0.f;
    }
    if (!g_hom.xrayFrom) return;
    float t = static_cast<float>(now - g_hom.xrayFrom) / 1000.f;
    // Held until he's reset out of the bail (user 2026-10-13: "Dont make the
    // bones fade away"; HomTrack ends it then).
    if ((!g_hom.inBail && !g_xrayTestShow) || !g_skate.active || !g_hom.posed) {
        g_hom.xrayFrom = 0;
        return;
    }
    float fade = std::fmin(1.f, t / 0.15f);
    if (DrawXrayBones(fade)) return; // Skate 3's bones (and the screen darkened); else plain lines
    CSprite2d::DrawRect(CRect(0.f, 0.f, SCREEN_WIDTH, SCREEN_HEIGHT), CRGBA(0, 6, 18, static_cast<unsigned char>(120.f * fade)));
    std::vector<RwIm2DVertex> v;
    auto put = [&](float x, float y, CRGBA c) {
        RwIm2DVertex p{};
        RwIm2DVertexSetScreenX(&p, x);
        RwIm2DVertexSetScreenY(&p, y);
        RwIm2DVertexSetScreenZ(&p, CSprite2d::NearScreenZ);
        RwIm2DVertexSetRecipCameraZ(&p, CSprite2d::RecipNearClip);
        RwIm2DVertexSetU(&p, 0.f, CSprite2d::RecipNearClip);
        RwIm2DVertexSetV(&p, 0.f, CSprite2d::RecipNearClip);
        RwIm2DVertexSetIntRGBA(&p, c.r, c.g, c.b, c.a);
        v.push_back(p);
    };
    auto screen = [](const CVector& p, CVector& out, float& scale) {
        RwV3d in{p.x, p.y, p.z}, o{};
        float w = 0.f, hh = 0.f;
        if (!CSprite::CalcScreenCoors(in, &o, &w, &hh, false)) return false;
        out = CVector(o.x, o.y, o.z), scale = w;
        return true;
    };
    auto line = [&](const CVector& a, const CVector& b, float width, CRGBA c) { // a thick line, world ends, width in metres
        CVector sa, sb;
        float wa, wb;
        if (!screen(a, sa, wa) || !screen(b, sb, wb)) return;
        float dx = sb.x - sa.x, dy = sb.y - sa.y, l = std::hypot(dx, dy);
        if (l < 0.5f) return;
        float nx = -dy / l, ny = dx / l, ha = width * wa * 0.5f, hb = width * wb * 0.5f;
        put(sa.x + nx * ha, sa.y + ny * ha, c), put(sa.x - nx * ha, sa.y - ny * ha, c), put(sb.x + nx * hb, sb.y + ny * hb, c);
        put(sa.x - nx * ha, sa.y - ny * ha, c), put(sb.x - nx * hb, sb.y - ny * hb, c), put(sb.x + nx * hb, sb.y + ny * hb, c);
    };
    const CCam& cam = TheCamera.m_aCams[TheCamera.m_nActiveCam];
    CVector camUp = Normalised(cam.m_vecUp, CVector(0.f, 0.f, 1.f)), camRight = Normalised(Cross(cam.m_vecFront, camUp), CVector(1.f, 0.f, 0.f)); // the screen's right and up
    for (int k = 0; k < kHomCount; k++) {
        float worst = g_hom.worst[k];
        if (worst < kHomHit) continue; // only the bones this bail hit
        CRGBA c = worst >= kHomBreak ? CRGBA(235, 35, 30, 255) : worst >= kHomHit ? CRGBA(250, 250, 245, 255) : CRGBA(70, 105, 150, 85);
        c.a = static_cast<unsigned char>(c.a * fade);
        if (strcmp(kHomBones[k].piece, "skull") != 0) {
            line(g_hom.a[k], g_hom.b[k], 0.045f, c);
        } else { // the skull: a ring round the head, facing the camera
            CVector centre = (g_hom.a[k] + g_hom.b[k]) * 0.5f;
            for (int i = 0; i < 14; i++) {
                float a0 = 2.f * kPi * i / 14.f, a1 = 2.f * kPi * (i + 1) / 14.f;
                line(centre + (camRight * std::cos(a0) + camUp * std::sin(a0)) * 0.11f, centre + (camRight * std::cos(a1) + camUp * std::sin(a1)) * 0.11f, 0.035f, c);
            }
        }
    }
    if (v.empty()) return;
    void *cull = nullptr, *ztest = nullptr;
    bool gotCull = RwRenderStateGet(rwRENDERSTATECULLMODE, &cull) != 0, gotZ = RwRenderStateGet(rwRENDERSTATEZTESTENABLE, &ztest) != 0;
    RwRenderStateSet(rwRENDERSTATECULLMODE, reinterpret_cast<void*>(rwCULLMODECULLNONE));
    RwRenderStateSet(rwRENDERSTATEZTESTENABLE, reinterpret_cast<void*>(FALSE));
    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, nullptr);
    RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, reinterpret_cast<void*>(TRUE));
    RwRenderStateSet(rwRENDERSTATESRCBLEND, reinterpret_cast<void*>(rwBLENDSRCALPHA));
    RwRenderStateSet(rwRENDERSTATEDESTBLEND, reinterpret_cast<void*>(rwBLENDINVSRCALPHA));
    RwIm2DRenderPrimitive(rwPRIMTYPETRILIST, v.data(), static_cast<RwInt32>(v.size()));
    if (gotCull) RwRenderStateSet(rwRENDERSTATECULLMODE, cull);
    if (gotZ) RwRenderStateSet(rwRENDERSTATEZTESTENABLE, ztest);
}

void DrawHud() {
    if (!g_skate.active || FrontEndMenuManager.m_bMenuActive || TheCamera.m_bWideScreenOn || CCutsceneMgr::ms_running) return;
    float W = SCREEN_WIDTH, H = SCREEN_HEIGHT, u = H / 448.f;
    ULONGLONG now = GetTickCount64();
    const ScoreHud& h = g_hud;
    if (g_cfg.radio && now < g_radio.nameUntil && !g_radio.stations.empty()) { // the station, where GTA shows it in a car
        Text(W * 0.5f, 20.f * u, 1.0f, StationName(g_radio.stations[g_radio.index]), g_radio.tuneAt ? CRGBA(150, 150, 150, 255) : kGrove,
             ALIGN_CENTER, FONT_MENU, u);
    }
    if (g_hud.marker.visible && !g_drop.open) DrawMarkerMenu(u);
    if (!g_cfg.hud) return;
    // The session's points, under GTA's money (which ends ~77 units down at
    // 1280x720, ~85 at the user's 2560x1440), or under the wanted stars
    // (~81-97 / ~105) while there are any. Their tops stay there; the label
    // is 5% and the number 15% smaller than they were (0.75, 1.1; the
    // user's sizes, 2026-10-08), so they only shrink away from both.
    CWanted* wanted = FindPlayerWanted();
    float scoreY = (wanted && wanted->m_nWantedLevel > 0 ? 118.f : 96.f) * u;
    Text(W - 30.f * u, scoreY, 0.75f * 0.95f, "SCORE", CRGBA(255, 255, 255, 230), ALIGN_RIGHT, FONT_SUBTITLES, u);
    Text(W - 30.f * u, scoreY + 12.f * 0.95f * u, 1.1f * 0.85f, Points(h.total), kGrove, ALIGN_RIGHT, FONT_PRICEDOWN, u);
    // The combo: its tricks, its points so far and multiplier, and the line timer.
    float fade = 1.f;
    bool running = h.now.sequence_active || h.combo || h.now.line_time > 0.f;
    if (!running && !h.feed.empty()) fade = 1.f - Ramp(static_cast<float>(now - h.feedAt), 1500.f, 2500.f);
    auto alpha = [&](CRGBA c) { return CRGBA(c.r, c.g, c.b, static_cast<unsigned char>(c.a * fade)); };
    float baseY = H - 92.f * u;
    // Under the tricks: the line's amount, then (a little apart) its timer bar.
    const float amountY = baseY + 20.f * u, barY = baseY + 46.f * u;
    bool amountShown = false;
    if (!h.feed.empty() && fade > 0.f) {
        std::string line;
        size_t first = h.feed.size() > 4 ? h.feed.size() - 4 : 0;
        if (first) line = "... + ";
        for (size_t i = first; i < h.feed.size(); i++) line += (i > first ? " + " : "") + h.feed[i];
        Text(W * 0.5f, baseY, 1.0f, line, alpha(h.bailed ? kBailRed : CRGBA(255, 255, 255, 255)), ALIGN_CENTER, FONT_SUBTITLES, u);
        // The line's amount: combos counted in it, plus the one under way.
        float points = h.line + (h.combo ? h.now.total - h.counted + (h.now.sequence_active ? h.now.sequence : 0.f) : 0.f);
        if (points >= 1.f && !h.bailed) {
            std::string score = Points(points);
            if (h.now.multiplier > 1.01f) {
                char mult[16];
                snprintf(mult, sizeof mult, "  x%.1f", h.now.multiplier);
                score += mult;
            }
            Text(W * 0.5f, amountY, 1.25f, score, alpha(kGrove), ALIGN_CENTER, FONT_PRICEDOWN, u);
            amountShown = true;
        }
    }
    // A finished line's points: a quick flash, then a neon glow fading away
    // (gone at once if a new line's amount takes their place).
    if (h.glowAt && !amountShown) {
        float t = static_cast<float>(now - h.glowAt) / 1000.f;
        float flash = t < 0.06f ? t / 0.06f : std::exp(-(t - 0.06f) * 7.f);
        float shown = 1.f - Ramp(t, 0.8f, kGlowTime);
        float size = 1.25f * (1.f + 0.08f * flash), centreY = amountY + 9.f * 1.25f * u;
        if (flash > 0.05f) { // the flash: a pale burst spreading out behind the points
            float halfW = 40.f * u + 30.f * u * (1.f - flash), halfH = 8.f * u + 6.f * u * (1.f - flash);
            SoftLight(W * 0.5f - halfW, centreY - halfH, W * 0.5f + halfW, centreY + halfH, 22.f * u,
                      CRGBA(215, 255, 220, static_cast<unsigned char>(110.f * kGlowLevel * flash)));
        }
        NeonText(W * 0.5f, centreY - 9.f * size * u - 6.f * u * t / kGlowTime, size, Points(h.glow), 1.f + 0.9f * flash, shown, u);
    }
    if (h.now.line_time > 0.f) { // the line timer: keep doing tricks before it runs out
        float half = 70.f * u, y = barY, edge = std::fmax(1.f, 1.f * u);
        Box(W * 0.5f - half - edge, y - edge, W * 0.5f + half + edge, y + 3.f * u + edge, CRGBA(0, 0, 0, 255)); // outline
        Box(W * 0.5f - half, y, W * 0.5f + half, y + 3.f * u, CRGBA(kGroveDark.r, kGroveDark.g, kGroveDark.b, 255));
        Box(W * 0.5f - half, y, W * 0.5f - half + 2.f * half * h.now.line_time, y + 3.f * u, kGrove);
    }
    for (const auto& p : h.popups) { // points rising as a combo lands, how it landed beside them
        float t = static_cast<float>(now - p.at) / 1600.f;
        CRGBA c = p.colour;
        c.a = static_cast<unsigned char>(255.f * (1.f - Ramp(t, 0.6f, 1.f)));
        float y = baseY - 22.f * u - 18.f * u * t;
        Text(W * 0.5f, y, 1.1f, p.text, c, ALIGN_CENTER, FONT_PRICEDOWN, u);
        if (p.grade) {
            float half = CFont::GetStringWidth(p.text.c_str(), true) * 0.5f; // in the font just set
            Text(W * 0.5f + half + 8.f * u, y + 3.f * u, 0.85f, p.grade, CRGBA(p.gradeColour.r, p.gradeColour.g, p.gradeColour.b, c.a),
                 ALIGN_LEFT, FONT_SUBTITLES, u);
        }
    }
    CFont::DrawFonts();
}

// The mix's volumes follow the game's own settings; it holds still while
// the game is paused or in the background.
void UpdateAudioMix() {
    if (!g_sound.Ready()) return;
    float sfx = FrontEndMenuManager.m_nPrefsSfxVolume / 64.f * g_cfg.soundVolume;
    float music = FrontEndMenuManager.m_nPrefsMusicVolume / 64.f * 0.7f; // GTA's radio plays 4 dB under the music volume
    g_sound.SetVolumes(sfx, music);
    g_sound.SetPaused(g_windowPaused || FrontEndMenuManager.m_bMenuActive || CTimer::m_UserPause || CTimer::m_CodePause);
    g_sound.Update();
}

void StartAudio() {
    std::string error = g_sound.Start();
    if (!error.empty()) {
        Log("Sound: %s; skating stays silent", error.c_str());
        return;
    }
    if (g_cfg.sounds) LoadSounds();
    std::string mf = Station::Load();
    if (!mf.empty()) Log("SK8-FM: %s", mf.c_str());
    LoadTrickNames();
}

// What CJ keeps of the board's motion when skating stops.
enum class Exit {
    Freeze,   // nothing: script warps, cutscenes, errors
    Momentum, // the board's velocity: deaths, knockdowns
    Hop,      // the velocity, plus a hop if rolling on the ground: getting off
};

void ResetAim();
void LetGo(const char* why, bool slingshot); // skitching, below

void Stop(const char* reason, bool touchPed, Exit exit = Exit::Freeze) {
    if (!g_skate.active) return;
    CloseReplay("skating stopped");
    g_skate.active = false;
    ResetAim();
    HomRestoreTime(); // Hall of Meat's slow motion never outlives skating
    g_hom.xrayFrom = 0, g_hom.inBail = false;
    LetGo("stopped skating", false);
    g_skitch.grab = 0.f;
    g_skitch.stickBlocked = false;
    std::string state = g_api.state(g_session);
    g_api.suspend_input(g_session);
    CPlayerPed* ped = g_skate.ped;
    g_skate.ped = nullptr;
    CVector v(0.f, 0.f, 0.f);
    // PhysicsGround, SlideGround (powerslides), GroundAnimation...; KnownAir is airborne.
    bool grounded = state.find("Ground") != std::string::npos;
    if (touchPed && ped) {
        ped->bDisableCollisionForce = g_skate.savedDisableCollisionForce;
        ped->bDontApplySpeed = g_skate.savedDontApplySpeed;
        if (g_cfg.carryMomentum && exit != Exit::Freeze) {
            const float* board = g_skate.pose.velocity;
            v = CVector(board[0], board[1], board[2]);
            float horizontal = std::sqrt(v.x * v.x + v.y * v.y);
            // SA overwrites a standing ped's speed every frame from his
            // animation, so momentum only survives while he's airborne:
            // mid-air he stays airborne; rolling fast he hops off.
            bool hop = exit == Exit::Hop && grounded && horizontal > g_cfg.hopSpeed;
            if (hop) v.z = std::fmax(v.z, g_cfg.hopUp);
            if (hop || !grounded) {
                ped->bIsStanding = false;
                ped->bWasStanding = false;
            }
        }
        ped->m_vecMoveSpeed = v * (1.f / 50.f); // SA speeds are per 50 fps frame
    }
    StopCamera(touchPed && exit != Exit::Freeze, !grounded);
    SilenceSounds();
    StopRadio();
    ResetHud();
    Log("Skating stopped: %s (state %s, CJ leaves at %.1f %.1f %.1f m/s)", reason, state.c_str(), v.x, v.y, v.z);
}

void Start(CPlayerPed* ped) {
    CVector pos = ped->GetPosition();
    CVector vel = ped->m_vecMoveSpeed * 50.f; // m/s
    bool airborne = !ped->bIsStanding;
    bool found = false;
    float ground = CWorld::FindGroundZFor3DCoord(pos.x, pos.y, pos.z + 1.f, &found, nullptr);
    float floorZ = found ? ground : pos.z - g_cfg.feetOffset;
    float feetZ = airborne ? pos.z - g_cfg.feetOffset : floorZ; // jumping on mid-air lands on the board
    if (!InstallWorldAt(CVector(pos.x, pos.y, floorZ), feetZ)) {
        Message("Skate failed to start (see SanAnskateas.log).");
        return;
    }
    float horizontal = std::sqrt(vel.x * vel.x + vel.y * vel.y);
    bool carry = g_cfg.carryMomentum && (horizontal > 0.5f || airborne);
    // Moving: point the board the way CJ is going, so his speed rolls it forward.
    float yaw = carry && horizontal > 1.f ? std::atan2(vel.y, vel.x)
                                          : ped->GetHeading() + kPi * 0.5f; // SA heading 0 faces +Y
    float spawn[3] = {pos.x, pos.y, feetZ + 0.05f};
    g_api.set_stance(g_session, g_cfg.goofy ? 1 : 0); // Skate 3's stance (Options > SAN ANSKATEAS), as he gets on
    if (!Check(g_api.activate(g_session, spawn, yaw), "sk_activate") ||
        !Check(g_api.get_pose(g_session, &g_skate.pose), "sk_get_pose")) {
        Message("Skate failed to start (see SanAnskateas.log).");
        return;
    }
    if (carry) {
        float along = vel.x * std::cos(yaw) + vel.y * std::sin(yaw); // boards don't roll sideways
        float v[3] = {along * std::cos(yaw), along * std::sin(yaw), airborne ? vel.z : 0.f};
        Check(g_api.set_velocity(g_session, v), "sk_set_velocity");
    }
    g_skate.ped = ped;
    g_skate.savedDisableCollisionForce = ped->bDisableCollisionForce;
    g_skate.savedDontApplySpeed = ped->bDontApplySpeed;
    // Collision stays on, so bullets, fists and cars still hit CJ; they just
    // can't push him off the skater's path.
    ped->bDisableCollisionForce = true;
    ped->bDontApplySpeed = true; // what FREEZE_CHAR_POSITION does
    // End whatever CJ was doing (a jump, a fall, a crouch) the way scripts
    // do with CLEAR_CHAR_TASKS_IMMEDIATELY, so nothing stale plays later.
    if (ped->m_pIntelligence) ped->m_pIntelligence->FlushImmediately(true);
    ped->bIsInTheAir = false;
    ped->bIsLanding = false;
    g_skate.active = true;
    ReplayClear(); // a replay starts from getting on
    if (!g_rig.ready || ped->m_pRwClump != g_rig.clump) SetupRig(ped);
    StartCamera();
    SilenceSounds();
    ResetHud();
    StartRadio();
    g_skate.padCheckAt = GetTickCount64() + 1000;
    g_skate.padChecked = false;
    PlaceCJ(ped);
    Log("Skating started at %.2f %.2f %.2f (ground %s, %s), CJ speed %.1f m/s, heading %.2f", pos.x, pos.y, feetZ,
        found ? "found" : "guessed", airborne ? "airborne" : "standing", horizontal, ped->GetHeading());
    Message("Skate: {Y} gets on/off the board. " + ToggleKeyIcon() + " or {L3} + {R3} returns to GTA.");
}

// Car hits. Stopped and slow cars (under kCarMovingSpeed) are part of Skate's
// world, so riding into one is Skate's own collision. Moving ones can't be
// (the world is rebuilt in the background), so the plugin watches them: when
// a moving car's own collision (its spheres, boxes and body mesh) touches the
// skater (spheres up his spine), now or within this frame's travel, Skate
// bails him its own way (its vehicle ejection) and respawns him after. Slower
// than kRollOverSpeed he's thrown along the car's way and off to the side he
// was on; faster, the car sweeps his legs and he goes up over it, tumbling
// back, while it carries on under him. Moving cars near him are told to ignore CJ
// in the game's own collision (set each frame; the game clears it once they're
// apart): to it the frozen CJ is a post, and it stopped cars dead on him.
constexpr float kRollOverSpeed = 9.f;      // m/s (about 20 mph)
constexpr float kBodyRadius = 0.2f;        // m, the spheres up his spine
constexpr float kKnockShare = 1.0f;        // of the car's speed relative to him, along its way...
constexpr float kKnockSide = 0.6f;         // ...and sideways, out of its path
constexpr float kKnockUp = 2.5f;           // m/s upward, so he's thrown, not dragged
constexpr float kRollShare = 0.5f;         // of the car's speed he keeps going up over it...
constexpr float kRollPass = 5.f;           // ...but it passes under him at least this fast (m/s)
constexpr float kRollClearance = 0.4f;     // m between its top and his lowest point (arms, tumbling)
constexpr float kRollMaxRise = 8.f;        // m/s up at most (about 3 m)
constexpr float kRollSpin = 6.f;           // rad/s, tumbling back over it (his joints soak up half)
constexpr float kBoardSide = 3.f;          // m/s, the board out of the car's way
constexpr float kGravity = 9.8f;           // m/s^2, Skate's
constexpr float kCarKeeps = 0.8f;          // of its speed, as if it spent the rest on him
constexpr ULONGLONG kHitCooldownMs = 2500; // one knock per bail

// The point of triangle abc nearest p (Ericson, Real-Time Collision Detection 5.1.5).
CVector ClosestOnTriangle(const CVector& p, const CVector& a, const CVector& b, const CVector& c) {
    CVector ab = b - a, ac = c - a, ap = p - a;
    float d1 = Dot(ab, ap), d2 = Dot(ac, ap);
    if (d1 <= 0.f && d2 <= 0.f) return a;
    CVector bp = p - b;
    float d3 = Dot(ab, bp), d4 = Dot(ac, bp);
    if (d3 >= 0.f && d4 <= d3) return b;
    float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.f && d1 >= 0.f && d3 <= 0.f) return a + ab * (d1 / (d1 - d3));
    CVector cp = p - c;
    float d5 = Dot(ab, cp), d6 = Dot(ac, cp);
    if (d6 >= 0.f && d5 <= d6) return c;
    float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.f && d2 >= 0.f && d6 <= 0.f) return a + ac * (d2 / (d2 - d6));
    float va = d3 * d6 - d5 * d4;
    if (va <= 0.f && d4 - d3 >= 0.f && d5 - d6 >= 0.f) return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    float denom = 1.f / (va + vb + vc);
    return a + ab * (vb * denom) + ac * (vc * denom);
}

// Whether a sphere at p (the model's own space) touches the collision.
bool TouchesCollision(const CCollisionData& d, const CVector& p, float r) {
    for (int i = 0; i < d.m_nNumSpheres; i++) {
        if ((p - d.m_pSpheres[i].m_vecCenter).Magnitude() < r + d.m_pSpheres[i].m_fRadius) return true;
    }
    for (int i = 0; i < d.m_nNumBoxes; i++) {
        const CVector &lo = d.m_pBoxes[i].m_vecMin, &hi = d.m_pBoxes[i].m_vecMax;
        CVector q(std::fmin(std::fmax(p.x, lo.x), hi.x), std::fmin(std::fmax(p.y, lo.y), hi.y), std::fmin(std::fmax(p.z, lo.z), hi.z));
        if ((p - q).Magnitude() < r) return true;
    }
    const auto* v = reinterpret_cast<const PackedVertex*>(d.m_pVertices);
    auto vertex = [&](unsigned i) { return CVector(v[i].x / 128.f, v[i].y / 128.f, v[i].z / 128.f); };
    for (int i = 0; v && i < d.m_nNumTriangles; i++) {
        const CColTriangle& t = d.m_pTriangles[i];
        if ((p - ClosestOnTriangle(p, vertex(t.m_nVertA), vertex(t.m_nVertB), vertex(t.m_nVertC))).Magnitude() < r) return true;
    }
    return false;
}

// The height (world z) of the car's collision surface over p: its hood, roof
// or whatever of its spheres, boxes and body mesh is highest there. False if
// none of it is under p.
bool CarTopAt(CVehicle* car, const CVector& p, float& z) {
    CColModel* col = car->GetColModel();
    const CMatrix& m = *car->m_matrix;
    CVector d = p - m.GetPosition();
    float x = Dot(d, m.GetRight()), y = Dot(d, m.GetForward()), top = -1e9f;
    if (const CCollisionData* data = col ? col->m_pColData : nullptr) {
        for (int i = 0; i < data->m_nNumSpheres; i++) {
            const CColSphere& s = data->m_pSpheres[i];
            float dx = x - s.m_vecCenter.x, dy = y - s.m_vecCenter.y, h = s.m_fRadius * s.m_fRadius - dx * dx - dy * dy;
            if (h > 0.f) top = std::fmax(top, s.m_vecCenter.z + std::sqrt(h));
        }
        for (int i = 0; i < data->m_nNumBoxes; i++) {
            const CVector &lo = data->m_pBoxes[i].m_vecMin, &hi = data->m_pBoxes[i].m_vecMax;
            if (x >= lo.x && x <= hi.x && y >= lo.y && y <= hi.y) top = std::fmax(top, hi.z);
        }
        const auto* v = reinterpret_cast<const PackedVertex*>(data->m_pVertices);
        auto vertex = [&](unsigned i) { return CVector(v[i].x / 128.f, v[i].y / 128.f, v[i].z / 128.f); };
        for (int i = 0; v && i < data->m_nNumTriangles; i++) {
            const CColTriangle& t = data->m_pTriangles[i];
            CVector a = vertex(t.m_nVertA), b = vertex(t.m_nVertB), c = vertex(t.m_nVertC);
            float det = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
            if (std::fabs(det) < 1e-6f) continue;
            float wa = ((b.y - c.y) * (x - c.x) + (c.x - b.x) * (y - c.y)) / det;
            float wb = ((c.y - a.y) * (x - c.x) + (a.x - c.x) * (y - c.y)) / det;
            if (wa >= 0.f && wb >= 0.f && wa + wb <= 1.f) top = std::fmax(top, wa * a.z + wb * b.z + (1.f - wa - wb) * c.z);
        }
    }
    if (top < -1e8f) return false;
    z = m.GetPosition().z + top * m.GetUp().z; // a car on its wheels, near enough
    return true;
}

// Whether the car's collision touches spheres up the skater's spine, now or
// after `ahead` seconds at their relative velocity.
bool CarTouches(CVehicle* car, const CVector& feet, const CVector& relative, float ahead) {
    CColModel* col = car->GetColModel();
    if (!col || !col->m_pColData || !car->m_matrix) return false;
    const CMatrix& m = *car->m_matrix;
    for (float t : {0.f, ahead}) {
        for (float h = 0.25f; h < 1.8f; h += 0.3f) {
            CVector d = feet + CVector(0.f, 0.f, h) - relative * t - m.GetPosition();
            CVector local(Dot(d, m.GetRight()), Dot(d, m.GetForward()), Dot(d, m.GetUp()));
            if ((local - col->m_boundSphere.m_vecCenter).Magnitude() > col->m_boundSphere.m_fRadius + kBodyRadius) continue;
            if (TouchesCollision(*col->m_pColData, local, kBodyRadius)) return true;
        }
    }
    return false;
}

// After an engine error (it once went NaN mid-air), put the skater back on
// the board where he was, with his speed, rather than ending the session. A
// second error within kRecoverMs ends it.
constexpr ULONGLONG kRecoverMs = 5000;
bool RecoverEngine(CPlayerPed* ped) {
    ULONGLONG now = GetTickCount64();
    if (now < g_skate.recoveredAt + kRecoverMs) return false;
    g_skate.recoveredAt = now;
    const float* r = g_skate.pose.root;
    const float* v = g_skate.pose.velocity;
    float at[3] = {r[12], r[13], r[14] + 0.1f};
    if (!std::isfinite(at[0] + at[1] + at[2])) {
        CVector p = ped->GetPosition();
        at[0] = p.x, at[1] = p.y, at[2] = p.z - g_cfg.feetOffset + 0.1f;
    }
    float velocity[3] = {0.f, 0.f, 0.f};
    if (std::isfinite(v[0] + v[1] + v[2])) velocity[0] = v[0], velocity[1] = v[1], velocity[2] = v[2];
    if (!Check(g_api.activate(g_session, at, ped->GetHeading() + kPi * 0.5f), "sk_activate") ||
        !Check(g_api.set_velocity(g_session, velocity), "sk_set_velocity") ||
        !Check(g_api.get_pose(g_session, &g_skate.pose), "sk_get_pose")) {
        return false;
    }
    Log("Recovered from the engine error: skater put back on the board at %.1f %.1f %.1f", at[0], at[1], at[2]);
    return true;
}

// Ctrl + the toggle key: restart the Skate engine without restarting the game,
// for when it misbehaves. Skating stops first, everything tied to the old
// engine (CJ's rig, the board, the world) is set up again for the new one,
// and the old engine is freed and a new one loaded on a background thread, as
// at startup (about 10 s). Freeing waits for the engine's thread, so it must
// not be the game's thread in case the engine is stuck.
void RestartEngine() {
    if (g_load.load(std::memory_order_acquire) == Load::Loading) {
        Message("Skate 3 is still loading...");
        return;
    }
    if (g_skate.active) Stop("restarting the Skate engine", true);
    g_rig.ready = false;
    for (BoardPart& part : g_board.parts) {
        if (part.texture) part.texture->Release();
    }
    g_board = Board{};
    g_world.pending = 0;
    g_world.hash = 0;
    g_world.cars.clear();
    g_readyAnnounced = false;
    SkSession* old = g_session;
    g_session = nullptr;
    g_load.store(Load::Loading, std::memory_order_release);
    Log("Restarting the Skate engine");
    Message("Restarting Skate 3...");
    std::thread([old] {
        if (old) g_api.session_free(old);
        LoadEngine();
    }).detach();
}

void CheckCarHits() {
    ULONGLONG now = GetTickCount64();
    CPlayerPed* ped = g_skate.ped;
    if (!ped || !CPools::ms_pVehiclePool) return;
    // A car he's going over carries on under him until he's past its tail
    // (it may brake, and he'd come down through it: it isn't in Skate's world).
    if (CVehicle* car = g_skate.underCar) {
        if (CTimer::m_snTimeInMilliseconds < g_skate.underUntil && CPools::ms_pVehiclePool->IsObjectValid(car)) {
            car->m_vecMoveSpeed.x = g_skate.underSpeed.x;
            car->m_vecMoveSpeed.y = g_skate.underSpeed.y;
        } else {
            g_skate.underCar = nullptr;
        }
    }
    const float* r = g_skate.pose.root;
    const float* sv = g_skate.pose.velocity;
    CVector feet(r[12], r[13], r[14]), skaterVelocity(sv[0], sv[1], sv[2]), up(0.f, 0.f, 1.f);
    const char* state = g_api.state(g_session);
    // Not on top of a bail already under way.
    bool canHit = now >= g_skate.hitsFrom && !strstr(state, "Wipeout") && !strstr(state, "Respawn");
    float frame = CTimer::ms_fTimeStep / 50.f; // s
    for (int i = 0; i < CPools::ms_pVehiclePool->m_nSize; i++) {
        CVehicle* car = CPools::ms_pVehiclePool->GetAt(i);
        if (!car || !car->m_matrix) continue;
        CVector centre = car->GetPosition();
        if ((centre - feet).Magnitude() > 15.f) continue;
        if (SkitchCar(car, 600)) { // holding its bumper isn't a crash
            car->m_pEntityIgnoredCollision = ped;
            continue;
        }
        CVector carVelocity = car->m_vecMoveSpeed * 50.f; // m/s
        float carSpeed = carVelocity.Magnitude();
        // Part of Skate's world: slow, and in the world Skate actually runs on.
        // One that has only just stopped isn't yet (a rebuild takes a moment):
        // until then it can still knock him, rather than him going through it.
        if (g_cfg.parkedCarsCollide ? LiveCar(car) && carSpeed < kCarLeaveSpeed : carSpeed < kCarMovingSpeed) continue;
        if (!car->m_pEntityIgnoredCollision || car->m_pEntityIgnoredCollision == ped) car->m_pEntityIgnoredCollision = ped;
        CVector relative = carVelocity - skaterVelocity;
        if (!canHit || relative.Magnitude() < kCarMovingSpeed || !CarTouches(car, feet, relative, frame)) continue;
        CVector along = Normalised(CVector(relative.x, relative.y, 0.f), CVector(1.f, 0.f, 0.f));
        float speed = CVector(relative.x, relative.y, 0.f).Magnitude();
        CVector knock, spin, boardKnock;
        float lift = 0.f, passTime = 0.f;
        bool over = false;
        if (carSpeed >= kRollOverSpeed) {
            // The bumper sweeps his legs: he starts on the hood (just behind
            // its front, under him) and goes up over the car, tumbling back,
            // while it passes under him. He rises just enough to stay clear
            // of its top (hood, windscreen, roof) all the way to its tail; a
            // car too tall or long for that (a bus) throws him instead.
            CVector carDir = Normalised(CVector(carVelocity.x, carVelocity.y, 0.f), along);
            const CMatrix& m = *car->m_matrix;
            const CBox& box = car->GetColModel()->m_boundBox;
            float dx = Dot(carDir, m.GetRight()), dy = Dot(carDir, m.GetForward());
            float tail = std::fmin(box.m_vecMin.x * dx, box.m_vecMax.x * dx) + std::fmin(box.m_vecMin.y * dy, box.m_vecMax.y * dy);
            float behind = Dot(feet - centre, carDir) - tail; // from him back to its tail
            float pass = std::fmax(kRollPass, carSpeed * (kCarKeeps - kRollShare)); // the car under him
            float hood, rise = 2.f;
            if (CarTopAt(car, feet - carDir * 0.6f, hood)) {
                float z0 = std::fmax(feet.z, hood + 0.1f);
                for (float t = 0.05f; pass * t < behind + 0.1f; t += 0.05f) {
                    float top;
                    if (CarTopAt(car, feet - carDir * (pass * t), top)) {
                        rise = std::fmax(rise, (top + kRollClearance - z0 + 0.5f * kGravity * t * t) / t);
                    }
                }
                over = rise <= kRollMaxRise;
                lift = z0 - feet.z;
                passTime = (behind + 0.3f) / pass;
            }
            if (over) {
                knock = carDir * std::fmax(0.f, carSpeed * kCarKeeps - pass) - skaterVelocity;
                knock.z = rise;
                spin = Cross(carDir, up) * kRollSpin;
                // The bumper sends the board out to his side, clear of the car
                // (his swept legs kick it on ahead of him).
                CVector offset(feet.x - centre.x, feet.y - centre.y, 0.f);
                boardKnock = knock + Normalised(offset - carDir * Dot(offset, carDir), Cross(up, carDir)) * kBoardSide;
            }
        }
        if (!over) {
            CVector offset(feet.x - centre.x, feet.y - centre.y, 0.f);
            CVector side = Normalised(offset - along * Dot(offset, along), Cross(up, along));
            knock = (along * kKnockShare + side * kKnockSide) * speed;
            knock.z = kKnockUp;
            lift = 0.f;
        }
        float k[3] = {knock.x, knock.y, knock.z}, w[3] = {spin.x, spin.y, spin.z}, b[3] = {boardKnock.x, boardKnock.y, boardKnock.z};
        // Hall of Meat: the knock's lift moves the whole body in a moment (a
        // car hit read as every bone broken, test 2026-10-11): not an impact.
        g_hom.quietUntilTick = g_skate.pose.tick + kHomQuietSteps;
        HomCarHit(car, relative); // the hit itself, on the bones at the car
        if (Check(g_api.knock(g_session, k, over ? w : nullptr, lift, over ? b : nullptr), "sk_knock")) {
            Log("Car hit (model %d at %.1f m/s, %.1f m/s against him): %s, knocked at %.1f %.1f %.1f m/s, lifted %.2f m",
                car->m_nModelIndex, carSpeed, relative.Magnitude(), over ? "over the car" : "thrown aside", k[0], k[1], k[2], lift);
        }
        car->m_vecMoveSpeed *= kCarKeeps;
        if (over) {
            g_skate.underCar = car;
            g_skate.underSpeed = car->m_vecMoveSpeed;
            g_skate.underUntil = CTimer::m_snTimeInMilliseconds + static_cast<unsigned>(1000.f * passTime) + 300;
        }
        g_skate.hitsFrom = now + kHitCooldownMs;
        g_skate.hits++;
        canHit = false; // the rest still get told to ignore CJ
    }
}

// ---------------------------------------------------------------- skitching
// (user 2026-10-11, "Version B", no tow speed limit). Rolling up behind a
// car or bike with its back within reach and pushing the left stick up grabs
// it; the left stick's x then moves him along the bumper, A or B lets go with
// all the speed (out at the bumper's side, a little slingshot as in Skate
// 2/3). RB/LB stay free: a one-handed gun aims from the other hand (user:
// skitching while aiming and shooting a one-handed gun). The engine's tow
// (sk_set_tow) pulls the board to a point behind the bumper at the car's
// speed and turns it with the car; he loses grip when he falls more than
// kSkitchLetGo behind, on leaving the ground or bailing, or when the car is gone.
constexpr float kSkitchReach = 1.3f;   // m from the board to its hold point, to grab on
constexpr float kSkitchBehind = 0.33f; // the board's middle behind where the car's body starts (m): his front foot stays behind the bumper, the board's nose goes under it
constexpr float kSkitchLetGo = 2.f;    // grip lost this far (m) from the hold point (1.2 lost a grab made 1.06 m out)
constexpr float kSkitchGain = 6.f;     // 1/s: distance from the hold point to speed
// m/s^2 the tow can give. User: GTA's drivers turn sharply and pull away
// hard: at 30 (and the engine's turn 4/12/3) a 10 m/s quarter turn dragged
// him 4.6 m off; at 60 (turn 8/40/6) offline tow.c held every traffic case
// (6-20 m/s, 0.5-2 rad/s corners, 5-8 m/s^2) within 0.2-0.4 m, all modes.
constexpr float kSkitchGrip = 60.f;
constexpr float kSlingshot = 1.5f;     // m/s more, letting go out at the bumper's side
constexpr float kSkitchBend = 0.75f;   // rad he bends over toward the car from the waist, holding on (0.6 until user 2026-10-13: "shoulders a little more forward")

// Where the hold can be, round him (g_skitch.around; user 2026-10-13, a
// screenshot: a stopped car's corner grabbed behind his back bent him over
// backwards, head to the sky): grabbed only from his leading shoulder round
// in front of his chest, not behind his back or across past his trailing
// side; holding, a point a little behind his back turns his chest toward it
// (no leaning back), and past the hold limits for kSkitchBadMs he lets go.
constexpr float kSkitchGrabBehind = -45.f * kPi / 180.f, kSkitchGrabAcross = 120.f * kPi / 180.f;
constexpr float kSkitchHoldBehind = -70.f * kPi / 180.f, kSkitchHoldAcross = 140.f * kPi / 180.f;
constexpr float kSkitchTwistMost = 0.6f; // rad his chest turns toward a point behind his back
constexpr ULONGLONG kSkitchBadMs = 300;

// The angle round him to `point` (see Skitch::around) from his leading
// shoulder `shoulder`, `lead` the way it points, `facing` his chest's way.
float AroundHim(const CVector& shoulder, const CVector& lead, const CVector& facing, const CVector& point) {
    CVector v = point - shoulder;
    v.z = 0.f;
    return std::atan2(Dot(v, facing), Dot(v, lead));
}

bool ReadAimPad(XINPUT_GAMEPAD& out);
void SkitchWeapon(CPlayerPed* ped); // below (the weapons)

// The car's real back, from its collision (its bounding box can reach past
// it: a Sentinel's box ends 0.25 m behind its taillights, and the hand held
// the air there): marching forward from the box's back edge at lateral offset
// `x` (car space), `firstY` is where the body starts (car space y),
// `lidY`/`lidTop` the point just inside it where its top is highest within 30
// cm (the trunk lid's edge, a bike's rear): where a hand holds on. World `lidTop`.
struct CarGrip {
    float boxY = 0.f, firstY = 0.f, lidY = 0.f, lidTop = 0.f;
};
bool GripOf(CVehicle* car, float x, CarGrip& g) {
    CColModel* col = car ? car->GetColModel() : nullptr;
    if (!col || !car->m_matrix) return false;
    const CMatrix& m = *car->m_matrix;
    const CBox& box = col->m_boundBox;
    float ground = car->GetPosition().z + box.m_vecMin.z;
    g.boxY = box.m_vecMin.y;
    auto topAt = [&](float y, float& z) {
        return CarTopAt(car, car->GetPosition() + m.GetRight() * x + m.GetForward() * y, z) && z > ground + 0.3f;
    };
    float y = box.m_vecMin.y, z = 0.f;
    while (y < box.m_vecMin.y + 1.f && !topAt(y, z)) y += 0.02f;
    if (y >= box.m_vecMin.y + 1.f) return false;
    g.firstY = y;
    float best = -1e9f;
    for (float t = y; t <= y + 0.3f; t += 0.02f) {
        if (topAt(t, z) && z > best + 0.03f) best = z, g.lidY = t; // the first place it gets (near) that high
    }
    g.lidTop = best;
    return true;
}

struct CarBack {
    CVector fwd, right; // horizontal axes
    CVector back;       // the middle of its back where its body starts, at its lid's height
    float cx = 0.f;     // car-space x of that middle
    float halfWidth = 0.f;
};

bool BackOf(CVehicle* car, CarBack& b) {
    CColModel* col = car ? car->GetColModel() : nullptr;
    if (!col || !car->m_matrix) return false;
    const CMatrix& m = *car->m_matrix;
    const CBox& box = col->m_boundBox;
    b.fwd = Normalised(CVector(m.GetForward().x, m.GetForward().y, 0.f), CVector(0.f, 1.f, 0.f));
    b.right = Normalised(Cross(b.fwd, CVector(0.f, 0.f, 1.f)), CVector(1.f, 0.f, 0.f));
    b.cx = (box.m_vecMin.x + box.m_vecMax.x) * 0.5f;
    b.halfWidth = (box.m_vecMax.x - box.m_vecMin.x) * 0.5f;
    CarGrip g{};
    if (!GripOf(car, b.cx, g)) return false;
    b.back = car->GetPosition() + m.GetRight() * b.cx + m.GetForward() * g.firstY;
    b.back.z = g.lidTop;
    return true;
}

// Where his hand holds the car, `lateral` along its back from the middle: the
// wrist just behind the lid's top edge, the palm on it.
bool HandOn(CVehicle* car, const CarBack& b, float lateral, CVector& hand) {
    CarGrip g{};
    if (!GripOf(car, b.cx + lateral, g)) return false;
    const CMatrix& m = *car->m_matrix;
    hand = car->GetPosition() + m.GetRight() * (b.cx + lateral) + m.GetForward() * (g.lidY - 0.02f);
    hand.z = g.lidTop + 0.04f;
    return true;
}

bool Skitchable(CVehicle* car) {
    if (!car || car->m_nStatus == STATUS_WRECKED || car->m_fHealth <= 0.f) return false;
    switch (car->m_nVehicleClass) {
    case VEHICLE_AUTOMOBILE: case VEHICLE_MTRUCK: case VEHICLE_QUAD: case VEHICLE_BIKE: case VEHICLE_BMX:
        return true;
    default:
        return false;
    }
}

void LetGo(const char* why, bool slingshot) {
    if (!g_skitch.holding) return;
    g_api.set_tow(g_session, nullptr, nullptr, nullptr, 0.f, 0.f);
    g_skitch.holding = false;
    g_skitch.releasedAt = GetTickCount64();
    // He leaves at the car's own speed: what the tow added to pull him in to
    // the bumper goes (letting go of a stopped car, it rolled him under it).
    // Out at the bumper's side, a little slingshot on top.
    CarBack b{};
    bool valid = CPools::ms_pVehiclePool && CPools::ms_pVehiclePool->IsObjectValid(g_skitch.car) && BackOf(g_skitch.car, b);
    if (valid) {
        const float* v = g_skate.pose.velocity;
        const float* r = g_skate.pose.root;
        CVector car = g_skitch.car->GetSpeed(CVector(r[12], r[13], r[14]) - g_skitch.car->GetPosition()) * 50.f;
        if (CVector(v[0] - car.x, v[1] - car.y, 0.f).Magnitude() < 3.f) { // he was being carried, not torn off
            float boost = slingshot && std::fabs(g_skitch.lateral) > b.halfWidth * 0.6f ? kSlingshot : 0.f;
            float leave[3] = {car.x + b.fwd.x * boost, car.y + b.fwd.y * boost, v[2]};
            Check(g_api.set_velocity(g_session, leave), "sk_set_velocity");
            if (boost > 0.f) why = "let go at the side (slingshot)";
        }
    }
    const float* v = g_skate.pose.velocity;
    Log("Skitch: %s at %.1f m/s", why, std::sqrt(v[0] * v[0] + v[1] * v[1]));
}

void UpdateSkitch(float dt) {
    Skitch& s = g_skitch;
    XINPUT_GAMEPAD pad{};
    ReadAimPad(pad);
    WORD pressedButtons = pad.wButtons & ~s.buttons;
    s.buttons = pad.wButtons;
    bool letGo = (pressedButtons & (XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B)) != 0;
    float ly = pad.sThumbLY / 32767.f;
    if (ly < 0.3f) s.stickBlocked = false;
    bool reaching = ly > 0.7f && !s.stickBlocked;
    // The hand goes to the car once it's free: a gun in it is handed over to
    // the other hand first (UpdateAim), his hands meeting before his chest.
    bool handFree = !(g_aim.swap > 0.f && g_aim.swap < 0.6f);
    s.grab = std::fmin(1.f, std::fmax(0.f, s.grab + (s.holding && handFree ? dt / 0.2f : -dt / 0.25f)));
    const float* r = g_skate.pose.root;
    CVector feet(r[12], r[13], r[14]);
    SkFeedback f{};
    g_api.feedback(g_session, &f);
    const char* state = g_api.state(g_session);
    bool riding = strstr(state, "Ground") && !strstr(state, "Wipeout") && !strstr(state, "Biped");
    if (s.holding) {
        CarBack b{};
        s.stickBlocked = true; // grabbing again needs the stick back down first
        if (letGo) return LetGo("let go", true);
        if (!CPools::ms_pVehiclePool->IsObjectValid(s.car) || !Skitchable(s.car) || !BackOf(s.car, b)) return LetGo("the car is gone", false);
        if (strstr(state, "Wipeout") || strstr(state, "Biped") || strstr(state, "Respawn")) return LetGo("bailed", false);
        ULONGLONG now = GetTickCount64();
        if (f.wheels > 0) s.airSince = 0;
        else if (!s.airSince) s.airSince = now;
        else if (now - s.airSince > 300) return LetGo("left the ground", false);
        // The car's back round past where a hand can hold it (behind his back,
        // or across past his trailing side): he lets go rather than contort.
        if (s.haveAround && s.grab >= 1.f && (s.around < kSkitchHoldBehind || s.around > kSkitchHoldAcross)) {
            if (!s.badSince) s.badSince = now;
            else if (now - s.badSince > kSkitchBadMs) {
                Log("Skitch: the hold was %.0f deg round him (%s)", s.around * 180.f / kPi, s.around < 0.f ? "behind his back" : "across his front");
                return LetGo("let go: the car's back swung out of his reach", false);
            }
        } else {
            s.badSince = 0;
        }
        float lx = std::fabs(pad.sThumbLX) < 8000 ? 0.f : pad.sThumbLX / 32767.f;
        float room = std::fmax(0.f, b.halfWidth - 0.25f);
        s.lateral = std::fmin(std::fmax(s.lateral + lx * 1.2f * dt, -room), room);
        s.carFwd = b.fwd;
        CVector hold = b.back + b.right * s.lateral - b.fwd * kSkitchBehind;
        CVector off(feet.x - hold.x, feet.y - hold.y, 0.f);
        if (off.Magnitude() > kSkitchLetGo) return LetGo("lost grip", false);
        CVector velocity = s.car->GetSpeed(hold - s.car->GetPosition()) * 50.f; // m/s at the hold point
        // While the car is still in the world Skate runs on (it was stopped:
        // solid), he isn't pulled in under its bumper yet, only carried along.
        if (LiveCar(s.car)) hold = CVector(feet.x, feet.y, feet.z);
        float target[3] = {hold.x, hold.y, feet.z}, v[3] = {velocity.x, velocity.y, velocity.z}, h[3] = {b.fwd.x, b.fwd.y, 0.f};
        Check(g_api.set_tow(g_session, target, v, h, kSkitchGain, kSkitchGrip), "sk_set_tow");
        if (!HandOn(s.car, b, s.lateral, s.hand)) s.hand = b.back + b.right * s.lateral;
        static int traced = 0;
        if (g_aim.test && ++traced % 30 == 0) { // test mode
            const float* bv = g_skate.pose.velocity;
            const CVector& cf = TheCamera.m_aCams[TheCamera.m_nActiveCam].m_vecFront;
            float camOff = (std::atan2(cf.y, cf.x) - std::atan2(b.fwd.y, b.fwd.x)) * 180.f / kPi;
            while (camOff > 180.f) camOff -= 360.f;
            while (camOff < -180.f) camOff += 360.f;
            Log("Skitch trace: car %.1f m/s, board %.1f m/s, %.2f m off the hold point, along the bumper %.2f, camera %.0f deg off the car's way, %s",
                velocity.Magnitude(), std::sqrt(bv[0] * bv[0] + bv[1] * bv[1]), off.Magnitude(), s.lateral, camOff, state);
        }
        return;
    }
    if (!reaching || !riding || f.wheels < 2 || !CPools::ms_pVehiclePool) return;
    // The nearest back in reach, the car going his way (or standing).
    const float* sv = g_skate.pose.velocity;
    CVector boardV(sv[0], sv[1], 0.f);
    CVehicle* best = nullptr;
    float bestDist = kSkitchReach, bestLateral = 0.f;
    for (int i = 0; i < CPools::ms_pVehiclePool->m_nSize; i++) {
        CVehicle* car = CPools::ms_pVehiclePool->GetAt(i);
        CarBack b{};
        if (!Skitchable(car) || (car->GetPosition() - feet).Magnitude() > 10.f || !BackOf(car, b)) continue;
        if (boardV.Magnitude() > 1.5f && Dot(Normalised(boardV, b.fwd), b.fwd) < 0.6f) continue;
        float rise = b.back.z - feet.z;
        if (rise < 0.2f || rise > 1.6f) continue;
        float room = std::fmax(0.f, b.halfWidth - 0.25f);
        float lateral = std::fmin(std::fmax(Dot(feet - b.back, b.right), -room), room);
        CVector hold = b.back + b.right * lateral - b.fwd * kSkitchBehind;
        float d = CVector(feet.x - hold.x, feet.y - hold.y, 0.f).Magnitude();
        if (d >= bestDist) continue;
        // Only from his leading shoulder round in front of him: not a car's
        // back behind his own back (user 2026-10-13: he bent over backwards).
        CVector hand;
        if (g_aim.haveChest && HandOn(car, b, lateral, hand)) {
            CVector up(0.f, 0.f, 1.f), lead = Dot(g_aim.chestRight, b.fwd) < 0.f ? g_aim.chestRight * -1.f : g_aim.chestRight;
            lead = Normalised(CVector(lead.x, lead.y, 0.f), b.fwd);
            CVector facing = Normalised(Cross(up, g_aim.chestRight), b.fwd);
            float around = AroundHim(g_aim.chestPos + lead * 0.17f, lead, facing, hand);
            if (around < kSkitchGrabBehind || around > kSkitchGrabAcross) {
                static ULONGLONG told = 0;
                if (GetTickCount64() > told + 2000) told = GetTickCount64(), Log("Skitch: not grabbed: the car's back is %.0f deg round him (%s)",
                                                                                      around * 180.f / kPi, around < 0.f ? "behind his back" : "across his front");
                continue;
            }
        }
        best = car, bestDist = d, bestLateral = lateral;
    }
    if (!best) return;
    s.car = best;
    s.holding = true;
    s.lateral = bestLateral;
    s.airSince = 0;
    s.haveAround = false, s.badSince = 0;
    // The arm on the car: his leading one, the shoulder toward the car (user
    // 2026-10-13: goofy, the left hand grabbed and the arm went through his
    // body: it was picked as the hand without the gun). Regular: the left;
    // goofy: the right (riding fakie, the other). A gun in that hand goes to
    // the other one (UpdateAim); a long gun is put away (SkitchWeapon).
    {
        CarBack b{};
        BackOf(best, b);
        s.carFwd = b.fwd;
        if (g_aim.haveChest) {
            s.leftArm = Dot(g_aim.chestRight, b.fwd) < 0.f; // his right shoulder trails
        } else { // no posed frame yet: by the stance setting
            s.leftArm = !g_cfg.goofy;
        }
        SkitchWeapon(g_skate.ped);
    }
    g_world.carsRebuildAt = 0; // out of Skate's world at once (it may be stopped: solid)
    Log("Skitch: grabbed model %d (%.1f m/s, %.2f m from the hold point)", best->m_nModelIndex, best->m_vecMoveSpeed.Magnitude() * 50.f, bestDist);
    CarGrip g{};
    CarBack b{};
    CVector hand;
    if (g_aim.test && GripOf(best, 0.f, g) && BackOf(best, b) && HandOn(best, b, s.lateral, hand)) { // tests: where he holds it
        const CMatrix& m = *best->m_matrix;
        auto* mi = static_cast<CVehicleModelInfo*>(CModelInfo::GetModelInfo(best->m_nModelIndex));
        float tailY = mi && mi->m_pVehicleStruct ? mi->m_pVehicleStruct->m_avDummyPos[1].y : 0.f;
        Log("Skitch geometry (car space y): box back %.2f, body starts %.2f, taillights %.2f, lid edge %.2f; hand at y %.2f, %.2f over the lid",
            g.boxY, g.firstY, tailY, g.lidY, Dot(hand - best->GetPosition(), m.GetForward()), hand.z - g.lidTop);
    }
}

// Skitching, his body (ApplyRig, before AimBody: a gun in his free hand aims
// from it). User 2026-10-13: "bends his knees more, and puts his shoulders a
// little more forward, while his head stays looking towards the front".
// Knees: everything above the legs comes down kSkitchCrouch and each leg is
// solved to keep its ankle where it was, the foot as it was on the board.
// Shoulders: bent over toward the car from the lower spine (kSkitchBend;
// arm trace 2026-10-11: standing tall his shoulder was 0.9 m from the car
// with 0.55 of arm; bent at the upper chest it barely moved them). Head:
// turned back up by what the bend tipped it, half at the neck, half at the
// head: it looks where it did riding, ahead.
constexpr float kSkitchCrouch = 0.2f;  // m his hips come down, holding on (0.12 still looked straight-legged in photos)
constexpr float kSkitchAimUp = 0.6f;   // of the lean he straightens up by, aiming (bent over, the aim twisted his chest round a tipped frame: he arched back, head to the sky)
void SkitchBody(RpHAnimHierarchy* h, RwMatrix* m) {
    if (g_skitch.grab <= 0.f || !CPools::ms_pVehiclePool || !CPools::ms_pVehiclePool->IsObjectValid(g_skitch.car)) return;
    auto id = [&](int boneId) { return RpHAnimIDGetIndex(h, boneId); };
    auto at = [&](int i) { return CVector(m[i].pos.x, m[i].pos.y, m[i].pos.z); };
    float w = g_skitch.grab * g_skitch.grab * (3.f - 2.f * g_skitch.grab);
    int legs[2][4] = {{id(41), id(42), id(43), id(44)}, {id(51), id(52), id(53), id(54)}};
    int spine = id(2), spine1 = id(3), chest = id(4), neck = id(5), head = id(8);
    int right[5] = {id(22), id(23), id(24), id(25), id(26)}, left[5] = {id(32), id(33), id(34), id(35), id(36)};
    if (spine < 0 || spine1 < 0 || chest < 0 || neck < 0 || head < 0 || right[0] < 0 || left[0] < 0) return;
    for (const auto& leg : legs)
        for (int b : leg)
            if (b < 0) return;
    const CVector up(0.f, 0.f, 1.f);
    CVector chestRight = Normalised(at(right[0]) - at(left[0]), CVector(1.f, 0.f, 0.f));
    CVector facing = Normalised(Cross(up, chestRight), CVector(0.f, 1.f, 0.f)); // where his chest faces (his knees bend that way)
    // Where the hold is round him, from the riding pose (UpdateSkitch lets go
    // past the limits; a point behind his back turns his chest, below).
    CVector lead = Normalised(CVector(chestRight.x, chestRight.y, 0.f) * (g_skitch.leftArm ? -1.f : 1.f), facing);
    g_skitch.around = AroundHim(at(g_skitch.leftArm ? left[0] : right[0]), lead, facing, g_skitch.hand);
    g_skitch.haveAround = true;
    // The knees.
    RwMatrix foot[2][2];
    CVector ankle[2], pole[2];
    for (int k = 0; k < 2; k++) {
        ankle[k] = at(legs[k][2]);
        foot[k][0] = m[legs[k][2]], foot[k][1] = m[legs[k][3]];
        CVector bend = at(legs[k][1]) - (at(legs[k][0]) + ankle[k]) * 0.5f; // the way the knee bends now
        pole[k] = bend.Magnitude() > 0.02f ? Normalised(bend, facing) : facing;
    }
    float drop = kSkitchCrouch * w;
    for (int i = 0; i < h->numNodes; i++) {
        int bone = h->pNodeInfo[i].nodeID;
        if (bone == 0 || bone == 42 || bone == 43 || bone == 44 || bone == 52 || bone == 53 || bone == 54) continue; // the root, the legs below the hips
        m[i].pos.z -= drop;
    }
    for (int k = 0; k < 2; k++) {
        SolveLimb(m, legs[k], 4, -1, ankle[k], pole[k]);
        // The foot (and toes) flat on the board as they were, at the ankle the
        // leg reached (the same spot unless the drop put it out of reach).
        CVector to = at(legs[k][2]) - ankle[k];
        for (int j = 0; j < 2; j++) {
            RwMatrix& b = m[legs[k][2 + j]];
            b = foot[k][j];
            b.pos = {foot[k][j].pos.x + to.x, foot[k][j].pos.y + to.y, foot[k][j].pos.z + to.z};
        }
    }
    // The shoulders, toward the car.
    int upper[21] = {spine, spine1, chest, neck, id(6), id(7), head, id(31), left[0], left[1], left[2], left[3], left[4],
                     id(21), right[0], right[1], right[2], right[3], right[4], id(301), id(302)};
    // A hold a little behind his back: his chest turns toward it (up to
    // kSkitchTwistMost) about his spine, his head turning back by half
    // (it keeps looking ahead), instead of bending over backwards.
    int headOnly[4] = {neck, id(6), id(7), head};
    float toward = Dot(Cross(up, lead), facing) >= 0.f ? 1.f : -1.f; // which way round turns his leading shoulder to his toes' side
    float twist = std::fmax(std::fmin(g_skitch.around, 0.f), -kSkitchTwistMost) * toward * w;
    if (twist != 0.f) {
        TurnBonesAbout(m, upper, 21, at(spine), up, twist);
        TurnBonesAbout(m, headOnly, 4, at(neck), up, -twist * 0.5f);
        facing = TurnAbout(facing, up, std::cos(twist), std::sin(twist));
    }
    // The lean: toward the hold, but never back over his heels.
    CVector toCar = g_skitch.hand - at(spine);
    CVector d = CVector(toCar.x, toCar.y, 0.f);
    d = Normalised(d - facing * std::fmin(Dot(d, facing), 0.f), lead);
    CVector axis = Normalised(Cross(up, d), CVector(1.f, 0.f, 0.f));
    float aimW = g_aim.havePoint ? g_aim.arm * g_aim.arm * (3.f - 2.f * g_aim.arm) : 0.f;
    float lean = kSkitchBend * w * (1.f - kSkitchAimUp * aimW);
    TurnBonesAbout(m, upper, 21, at(spine), axis, lean);
    // The head back up: half at the neck, half at the head.
    int neckSet[4] = {neck, id(6), id(7), head}, headSet[3] = {id(6), id(7), head};
    TurnBonesAbout(m, neckSet, 4, at(neck), axis, -lean * 0.5f);
    TurnBonesAbout(m, headSet, 3, at(head), axis, -lean * 0.5f);
}

// The leading hand on the car's back while skitching, eased in and out
// (after AimBody and GTA's arms: it keeps its hold whatever they do).
void SkitchArm(RpHAnimHierarchy* h, RwMatrix* m) {
    if (g_skitch.grab <= 0.f || !CPools::ms_pVehiclePool || !CPools::ms_pVehiclePool->IsObjectValid(g_skitch.car)) return;
    auto id = [&](int boneId) { return RpHAnimIDGetIndex(h, boneId); };
    auto at = [&](int i) { return CVector(m[i].pos.x, m[i].pos.y, m[i].pos.z); };
    int right[5] = {id(22), id(23), id(24), id(25), id(26)}, left[5] = {id(32), id(33), id(34), id(35), id(36)};
    if (right[2] < 0 || left[2] < 0) return;
    float w = g_skitch.grab * g_skitch.grab * (3.f - 2.f * g_skitch.grab);
    bool useLeft = g_skitch.leftArm; // chosen at the grab (UpdateSkitch)
    const int* arm = useLeft ? left : right;
    CVector hand = at(arm[2]), target = hand + (g_skitch.hand - hand) * w;
    CVector out = Normalised(at(arm[0]) - (at(left[0]) + at(right[0])) * 0.5f, CVector(1.f, 0.f, 0.f));
    CVector pole = Normalised(out * 0.6f - CVector(0.f, 0.f, 0.8f), CVector(0.f, 0.f, -1.f));
    SolveLimb(m, arm, 5, id(useLeft ? 302 : 301), target, pole, useLeft ? 1 : 0);
    static int traced = 0;
    if (g_aim.traceArms && ++traced % 20 == 0) { // tests (SK_ARM_TRACE 1): can the arm reach the car
        CVector sh = at(arm[0]);
        float len = (at(arm[1]) - sh).Magnitude() + (at(arm[2]) - at(arm[1])).Magnitude();
        Log("Skitch arm: %s, shoulder %.2f %.2f %.2f, hand target %.2f %.2f %.2f (%.2f m away, arm %.2f), missed by %.2f, weight %.2f",
            useLeft ? "left" : "right", sh.x, sh.y, sh.z, g_skitch.hand.x, g_skitch.hand.y, g_skitch.hand.z, (g_skitch.hand - sh).Magnitude(), len,
            (at(arm[2]) - target).Magnitude(), w);
    }
    CarBack b{};
    if (BackOf(g_skitch.car, b)) AlignHand(m, arm + 2, 3, 0, 1, b.fwd, CVector(0.f, 0.f, -1.f), w); // fingers over the edge, palm down
}

// Skate only reads XInput pads; say so once if it hasn't found one.
void CheckPad() {
    if (g_skate.padChecked || GetTickCount64() < g_skate.padCheckAt) return;
    g_skate.padChecked = true;
    int pad = g_api.controller(g_session);
    Log("Skate is reading controller %d", pad);
    if (pad < 0) Message("No Xbox controller found. Skate 3 needs one (DS4Windows works).");
}

// The skater drives everything; the game's own controls would make CJ act too.
void BlockPlayerPad() {
    CPad::GetPad(0)->NewState = CControllerState{};
}

void LogStats(CPlayerPed* ped) {
    ULONGLONG now = GetTickCount64();
    if (now < g_skate.nextStatsLog) return;
    g_skate.nextStatsLog = now + 2000;
    const SkPose& p = g_skate.pose;
    float speed = std::sqrt(p.velocity[0] * p.velocity[0] + p.velocity[1] * p.velocity[1] + p.velocity[2] * p.velocity[2]);
    CVector at = ped->GetPosition();
    Log("tick=%llu state=%s speed=%.2f m/s skater=%.2f %.2f %.2f cj=%.2f %.2f %.2f heading=%.2f standing=%d pad=%d",
        p.tick, g_api.state(g_session), speed, p.root[12], p.root[13], p.root[14], at.x, at.y, at.z,
        ped->GetHeading(), ped->bIsStanding ? 1 : 0, g_api.controller(g_session));
}

// Skate's wipeout checks (request numbers) in words, for the bail log.
const char* WipeoutCheck(unsigned n) {
    switch (n) {
    case 0: return "the body or arms hit something";
    case 1: return "the body was pushed out of its pose";
    case 2: return "the board hit something at speed";
    case 3: return "the board twisted out from under the feet";
    case 6: return "landed too hard";
    case 8: return "landed on a grind too hard";
    case 10: return "slid off the end of a slide";
    case 17: return "fell off a grind";
    default: return nullptr;
    }
}

// One log line per bail: where, from what, and which of Skate's checks
// threw the skater (the first one is the cause; the rest follow from it).
void LogBail(const SkFeedback& f) {
    static uint32_t lastBails = 0, onBoard = 0; // the last state riding, in the air or grinding
    if (f.state >= 100 && f.state < 500 && f.state != 300) onBoard = f.state;
    if (f.bails < lastBails) lastBails = f.bails; // a new engine session
    if (f.bails == lastBails) return;
    lastBails = f.bails;
    // A run-out (stepping off at speed) comes between the cause and the
    // fall, so this is what he was doing on the board before it.
    const char* doing = onBoard >= 400 ? "grinding" : onBoard >= 200 ? "in the air" : "riding";
    std::string why;
    if (f.bail_first_check == 0xFFFFFFFFu) why = "no check (a car hit, or Skate's own bail)";
    for (unsigned n = 0; n < 64; n++) {
        if (!(f.bail_checks[n / 32] >> (n % 32) & 1)) continue;
        const char* name = WipeoutCheck(n);
        std::string item = name ? std::string(name) + " (" + std::to_string(n) + ")" : "check " + std::to_string(n);
        if (n == f.bail_first_check) why = item + (why.empty() ? "" : ", then " + why);
        else why += (why.empty() ? "" : ", ") + item;
    }
    const float* r = g_skate.pose.root;
    Log("Bail at %.2f %.2f %.2f after %s, %.1f m/s: %s", r[12], r[13], r[14], doing, f.bail_speed, why.c_str());
}

// ------------------------------------------------------------ automated test

// gta-sa.exe -sktest [script]: the plugin loads a save from the main menu,
// follows the script (see test_script.h), photographs CJ into
// SanAnskateas-test\ and quits the game, so the skeleton fitting can be
// checked without anyone at the controls. Normal launches never get here.
struct AutoTest {
    bool enabled = false;
    std::vector<TestCommand> commands;
    size_t next = 0;                      // the command to start next
    const TestCommand* running = nullptr; // a Place, Wait, Pad or Shoot under way
    int left = 0;                         // its frames or engine steps still to go
    int loadSlot = 0;                     // from the script's load command
    int gameFrames = 0;                   // frames of gameplay so far
    int shots = 0;
    std::wstring outDir;
    // The shot under way: which angle, how long the camera has held it, and
    // the photo drawingEvent takes at the end of the frame's 3D.
    size_t angle = 0;
    int angleFrames = 0;
    bool grabDue = false;
    bool screenDue = false; // a screen command: the whole frame, HUD included
    bool grabbed = false;
    std::string grabError;
    ContactSheet sheet;
    std::atomic<bool> done{false};
    std::atomic<ULONGLONG> quitAt{0};
    float timeScale = 1.f; // the game's, put back after a photo
    // The last test car holds its speed (driverless cars brake) until it hits
    // the skater or cruiseLeft seconds run out.
    CVehicle* cruise = nullptr;
    CVehicle* lastCar = nullptr; // the last test car, logged with each screen
    std::vector<int> peds;       // `ped`'s pedestrians (pool references), for `pedlog`
    // `roll`: the tow brings the board up to this velocity (Skate's speed
    // model undoes a velocity set once), for rollLeft seconds.
    CVector rollAlong;
    float rollLeft = 0.f;
    // `towcar`/`drive`: a car the script drives (skitching tests).
    CVehicle* driven = nullptr;
    float driveSpeed = 0.f, driveTarget = 0.f, driveAccel = 0.f, driveTurn = 0.f, driveHeading = 0.f;
    CVector cruiseSpeed; // as m_vecMoveSpeed
    int cruiseHits = 0;  // g_skate.hits when it set off
    float cruiseLeft = 0.f;
    float stepTime = 0.f; // game time the skater hasn't stepped yet (s)
    int wanted = 0;       // a wanted level the script asked for (police are off otherwise)
    int menuTour = 0;     // frames into a menutour (0: none under way)
    std::array<int, kMenuOptions> menuSaved = [] { std::array<int, kMenuOptions> v; v.fill(-1); return v; }();
} g_test;

bool TestRunning() {
    return g_test.enabled;
}

uint32_t TestSaveGame(int slot, bool raw); // below (saves)

constexpr ULONGLONG kTestTimeoutMs = 6 * 60 * 1000; // the whole run, from launch
constexpr int kSettleFrames = 90;                    // after the save loads
constexpr int kShotHoldFrames = 3;                   // frames an angle holds before its photo
constexpr int kCellWidth = 400, kCellHeight = 533;  // one view on a contact sheet

void FinishTest(const char* why) {
    if (g_test.done.exchange(true)) return;
    Log("Test finished: %s (%d photos)", why, g_test.shots);
    for (int i = 0; i < kMenuOptions; i++) { // a menutour changed the player's settings: put them back
        if (g_test.menuSaved[i] >= 0 && g_menuOptions[i].value != g_test.menuSaved[i]) {
            g_menuOptions[i].value = g_test.menuSaved[i];
            OnMenuOption(i, g_test.menuSaved[i]);
        }
    }
    g_testCamera.on = false;
    g_test.quitAt = GetTickCount64();
    RsGlobal.quit = true;
}

// Where CJ's feet are, and which way the board (or CJ) points along the ground.
void TestSubject(CPlayerPed* ped, CVector& feet, CVector& forward) {
    if (g_skate.active && !g_replay.active) {
        const float* r = g_skate.pose.root;
        feet = CVector(r[12], r[13], r[14]);
        forward = CVector(-r[4], -r[5], 0.f); // the root's -Y (see PlaceCJ)
    } else {
        feet = ped->GetPosition() - CVector(0.f, 0.f, g_cfg.feetOffset);
        forward = ped->GetForward();
        forward.z = 0.f;
    }
    forward = Normalised(forward, CVector(0.f, 1.f, 0.f));
}

// A camera `degrees` round CJ (0 = ahead of him, 90 = his left), looking at him.
CamPose OrbitPose(CPlayerPed* ped, const TestCommand& c, float degrees) {
    CVector feet, forward;
    TestSubject(ped, feet, forward);
    CVector up(0.f, 0.f, 1.f);
    CVector left = Cross(up, forward);
    float a = degrees * kPi / 180.f;
    CVector target = feet + up * c.target;
    // aim=<bone ID>: at that bone, as last drawn.
    RpHAnimHierarchy* h = c.aim && g_rig.ready && ped->m_pRwClump ? GetAnimHierarchyFromSkinClump(ped->m_pRwClump) : nullptr;
    int bone = h ? RpHAnimIDGetIndex(h, c.aim) : -1;
    if (g_replay.active && bone >= 0 && bone < h->numNodes) {
        const auto& pos=RpHAnimHierarchyGetMatrixArray(h)[bone].pos;
        target=CVector(pos.x,pos.y,pos.z);
    } else if (c.aim == 24 || c.aim == 34) { // the hands as drawn (sk_rig_pose's have no aiming arms)
        target = g_drawnHand[c.aim == 34 ? 1 : 0];
    } else if (bone >= 0 && bone < g_rig.bones) {
        const float* m = &g_rig.matrices[static_cast<size_t>(bone) * 16];
        target = CVector(m[12], m[13], m[14]);
    }
    CVector pos = target + (forward * std::cos(a) + left * std::sin(a)) * c.distance + up * c.height;
    return {pos, Normalised(target - pos, forward), up, GameFov(c.fov)};
}

// One frame of a shot; true once every angle is photographed and the sheet saved.
bool ShootFrame(CPlayerPed* ped) {
    const TestCommand& c = *g_test.running;
    if (g_test.grabbed || !g_test.grabError.empty()) {
        if (!g_test.grabError.empty()) {
            Log("Test: photo %s at %.0f degrees failed: %s", c.name.c_str(), c.angles[g_test.angle], g_test.grabError.c_str());
        }
        g_test.grabbed = false;
        g_test.grabError.clear();
        g_test.angle++;
        g_test.angleFrames = 0;
    }
    if (g_test.angle >= c.angles.size()) {
        g_testCamera.on = false;
        CTimer::ms_fTimeScale = g_test.timeScale; // the game's world runs on again
        wchar_t number[16];
        swprintf(number, 16, L"\\%02d-", ++g_test.shots);
        std::wstring path = g_test.outDir + number + std::wstring(c.name.begin(), c.name.end()) + L".png";
        std::string error;
        if (g_test.sheet.Save(path, error)) Log("Test: saved %s", Utf8(path).c_str());
        else Log("Test: could not save %s: %s", Utf8(path).c_str(), error.c_str());
        float d[18] = {};
        if (g_api.rig_debug(g_session, d, 18) >= 18) {
            for (int arm = 0; arm < 2; arm++) {
                const float* a = d + arm * 9;
                Log("Test:   arm %d: solved %.0f, roll %.0f -> %.0f, clavicle lift %.0f, arm %.0f / bind %.0f from down, "
                    "grip %.2f, board under feet %.2f, grab hand short by %.1f cm",
                    arm, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]);
            }
        }
        return true;
    }
    g_testCamera.pose = OrbitPose(ped, c, c.angles[g_test.angle]);
    g_testCamera.on = true;
    g_test.grabDue = ++g_test.angleFrames >= kShotHoldFrames;
    return false;
}

// drawingEvent: the frame's 3D is drawn and the HUD isn't yet. Takes the
// photo a shot asked for this frame.
void TestGrab() {
    if (!g_test.grabDue || !g_test.running) return;
    g_test.grabDue = false;
    const TestCommand& c = *g_test.running;
    char caption[160];
    snprintf(caption, sizeof caption, "%02d %s  %.0f deg  %s  e%.2f s%.2f", g_test.shots + 1, c.name.c_str(),
             c.angles[g_test.angle], g_skate.active ? g_api.state(g_session) : "on foot", g_cfg.elbowFollow,
             g_cfg.shoulderFollow);
    std::string text = caption;
    auto* device = static_cast<IDirect3DDevice9*>(GetD3DDevice());
    if (!device) {
        g_test.grabError = "no D3D device";
        return;
    }
    if (g_xrayTestShow) DrawXray(); // the X-ray is drawn with the HUD, after this photo: in it too
    if (g_test.sheet.Grab(device, static_cast<int>(g_test.angle), std::wstring(text.begin(), text.end()), g_test.grabError)) {
        g_test.grabbed = true;
    }
}

// drawHudEvent, after our HUD: the screen command's photo of the whole frame.
void TestScreen() {
    if (!g_test.screenDue || !g_test.running) return;
    g_test.screenDue = false;
    auto* device = static_cast<IDirect3DDevice9*>(GetD3DDevice());
    if (!device) {
        g_test.grabError = "no D3D device";
        return;
    }
    std::string caption = std::to_string(g_test.shots + 1) + " " + g_test.running->name + "  " +
                          (g_skate.active ? g_api.state(g_session) : "on foot");
    if (g_test.sheet.Grab(device, 0, std::wstring(caption.begin(), caption.end()), g_test.grabError)) g_test.grabbed = true;
}

// A photo of the frame being drawn (the pause menu included), taken at once.
void MenuPhoto(const char* name) {
    auto* device = static_cast<IDirect3DDevice9*>(GetD3DDevice());
    int width = 1280, height = static_cast<int>(width * SCREEN_HEIGHT / std::fmax(1.f, SCREEN_WIDTH));
    std::string caption = std::to_string(g_test.shots + 1) + " " + name, error;
    g_test.sheet.Begin(1, 1, width, height);
    wchar_t number[16];
    swprintf(number, 16, L"\\%02d-", ++g_test.shots);
    std::wstring path = g_test.outDir + number + std::wstring(name, name + strlen(name)) + L".png";
    if (device && g_test.sheet.Grab(device, 0, std::wstring(caption.begin(), caption.end()), error) && g_test.sheet.Save(path, error)) {
        Log("Test: saved %s", Utf8(path).c_str());
    } else {
        Log("Test: menu photo %s failed: %s", name, device ? error.c_str() : "no D3D device");
    }
}

// The menutour command, a step each menu frame: Options, then our page,
// then each option changed through the menu's own input handling (as the
// pad's left/right would), photographed along the way, then the menu closes.
void MenuTourFrame() {
    if (!g_test.menuTour) return;
    CMenuManager& m = FrontEndMenuManager;
    int t = g_test.menuTour++;
    char exit = 0;
    // Presses only ever land on our page (or our entry on Options): on any
    // other page the tour stops and the menu closes.
    auto onOurs = [&] {
        settings_menu::Page* pages = settings_menu::Table();
        return pages && m.m_nCurrentMenuPage == settings_menu::g.page && settings_menu::IsOurs(pages[settings_menu::g.page]);
    };
    auto press = [&](int entry, int leftRight, bool enter) {
        if (!onOurs()) {
            Log("Test: menutour stopped: not on our page (page %d)", m.m_nCurrentMenuPage);
            m.m_bShutDownFrontEndRequested = true;
            g_test.menuTour = 0;
            return;
        }
        m.m_nCurrentMenuEntry = entry;
        m.ProcessMenuOptions(static_cast<char>(leftRight), &exit, enter ? 1 : 0);
    };
    if (t == 5) m.SwitchToNewScreen(settings_menu::kBorrowedPage); // as GTA has it, never borrowed yet
    if (t == 15) MenuPhoto("menu-borrowed-page-untouched");
    if (t == 20) m.SwitchToNewScreen(settings_menu::kOptionsPage);
    if (t == 40) MenuPhoto("menu-options");
    if (t == 45) { // Enter on our Options entry (only on the Options page)
        settings_menu::Page* pages = settings_menu::Table();
        for (int i = 0; pages && m.m_nCurrentMenuPage == settings_menu::kOptionsPage && i < 12; i++) {
            if (settings_menu::Named(pages[settings_menu::kOptionsPage].items[i], settings_menu::kEntryKey)) {
                m.m_nCurrentMenuEntry = i;
                m.ProcessMenuOptions(0, &exit, 1);
                break;
            }
        }
        Log("Test: menu page %d (ours %d, filled %d)", m.m_nCurrentMenuPage, settings_menu::g.page, onOurs() ? 1 : 0);
    }
    if (t == 65) MenuPhoto("menu-page");
    if (t == 70) press(0, 1, false);  // difficulty: Easy -> Normal
    if (t == 72) press(1, 1, false);  // camera: High -> Low
    if (t == 74) press(2, 1, false);  // trucks: one tighter
    if (t == 76) press(2, 1, false);  // and another
    if (t == 78 && g_test.menuTour) m.m_nCurrentMenuEntry = 2;
    if (t == 80) press(8, 1, false); // Pose: Stiff -> Slouch, through native menu input
    if (t == 85) MenuPhoto("menu-pose-slouch");
    if (t == 87) press(8, 1, false); // Slouch -> Buff
    if (t == 92) MenuPhoto("menu-pose-buff");
    if (!g_test.menuTour) return;
    if (t == 95) MenuPhoto("menu-changed");
    // Back on Options, the borrowed page must be GTA's question again (only
    // looked at), and Mod Loader's page must still open.
    if (t == 100) m.SwitchToNewScreen(-2); // back
    if (t == 115) m.SwitchToNewScreen(settings_menu::kBorrowedPage);
    if (t == 130) {
        MenuPhoto("menu-borrowed-page-restored");
        if (settings_menu::Page* pages = settings_menu::Table()) {
            const settings_menu::Page& p = pages[settings_menu::kBorrowedPage];
            for (int i = 0; i < 4; i++) {
                Log("Test: borrowed page item %d: action %d '%.8s' type %d target %d at %u,%u (original action %d '%.8s' at %u,%u)", i,
                    p.items[i].action, p.items[i].name, p.items[i].type, p.items[i].target, p.items[i].x, p.items[i].y,
                    settings_menu::g.original.items[i].action, settings_menu::g.original.items[i].name, settings_menu::g.original.items[i].x,
                    settings_menu::g.original.items[i].y);
            }
        }
    }
    if (t == 135) m.SwitchToNewScreen(settings_menu::kOptionsPage);
    if (t == 140) {
        settings_menu::Page* pages = settings_menu::Table();
        for (int i = 0; pages && m.m_nCurrentMenuPage == settings_menu::kOptionsPage && i < 12; i++) {
            if (settings_menu::Named(pages[settings_menu::kOptionsPage].items[i], "ML_FEO")) { // Mod Loader's entry: opens its page
                m.m_nCurrentMenuEntry = i;
                m.ProcessMenuOptions(0, &exit, 1);
                break;
            }
        }
    }
    if (t == 160) MenuPhoto("menu-mod-loader");
    if (t == 165) {
        m.m_bShutDownFrontEndRequested = true;
        g_test.menuTour = 0;
        Log("Test: menu closed: difficulty %s, camera %s, trucks %d", g_cfg.difficulty.c_str(), g_cfg.lowCamera ? "low" : "high", g_cfg.trucks);
    }
}

void StartCommand(const TestCommand& c, CPlayerPed* ped) {
    using Kind = TestCommand::Kind;
    switch (c.kind) {
    case Kind::Radio: {
        int id = c.name == "sk8fm" ? kStationSk8 : c.name == "off" ? kStationOff : std::atoi(c.name.c_str());
        if (!g_radio.built) BuildStations();
        auto it = std::find(g_radio.stations.begin(), g_radio.stations.end(), id);
        if (it == g_radio.stations.end()) {
            Log("Test: radio %s isn't one of the stations", c.name.c_str());
            return;
        }
        g_radio.index = static_cast<int>(it - g_radio.stations.begin());
        g_radio.tuneAt = 0;
        g_radio.nameUntil = GetTickCount64() + 2500;
        if (g_skate.active) Tune(id);
        Log("Test: radio %s", c.name.c_str());
        return;
    }
    case Kind::Find: { // where a map model stands (its area must be loaded: place near it first)
        int model = -1;
        if (!CModelInfo::GetModelInfo(c.name.c_str(), &model) || model < 0) {
            Log("Test: find: no model called %s", c.name.c_str());
            return;
        }
        int found = 0;
        auto report = [&](CEntity* e, const char* kind) {
            if (!e || e->m_nModelIndex != model) return;
            CVector at = e->GetPosition();
            Log("Test: find: %s %s at %.1f %.1f %.1f, heading %.0f degrees", kind, c.name.c_str(), at.x, at.y, at.z,
                e->GetHeading() * 180.f / kPi);
            found++;
        };
        for (int i = 0; CPools::ms_pBuildingPool && i < CPools::ms_pBuildingPool->m_nSize; i++) report(CPools::ms_pBuildingPool->GetAt(i), "building");
        for (int i = 0; CPools::ms_pDummyPool && i < CPools::ms_pDummyPool->m_nSize; i++) report(CPools::ms_pDummyPool->GetAt(i), "dummy");
        if (!found) Log("Test: find: %s isn't placed in the loaded areas", c.name.c_str());
        return;
    }
    case Kind::MenuTour: {
        for (int i = 0; i < kMenuOptions; i++) {
            if (g_test.menuSaved[i] < 0) g_test.menuSaved[i] = g_menuOptions[i].value;
        }
        // Start from the defaults: Easy, High, the middle bar, traffic bumps off, auto icons.
        const int defaults[kMenuOptions] = {0, 0, 4, 0, 0, 0, 0, 0, 0};
        for (int i = 0; i < kMenuOptions; i++) {
            if (g_menuOptions[i].value != defaults[i]) OnMenuOption(i, g_menuOptions[i].value = defaults[i]);
        }
        g_test.running = &c;
        g_test.menuTour = 1;
        FrontEndMenuManager.m_bStartUpFrontEndRequested = true;
        return;
    }
    case Kind::Drop: { // an object dropper object ahead/left of CJ, turned relative to him
        float h = ped->GetHeading(), ahead = c.args[1], left = c.args[2];
        CVector at = ped->GetPosition() + CVector(-std::sin(h), std::cos(h), 0.f) * ahead + CVector(-std::cos(h), -std::sin(h), 0.f) * left;
        bool found = false;
        at.z = CWorld::FindGroundZFor3DCoord(at.x, at.y, at.z + 2.f, &found, nullptr);
        if (!found) at.z = ped->GetPosition().z - g_cfg.feetOffset;
        int kind = static_cast<int>(c.args[0]);
        bool ok = g_dropper.Place(g_api, kind, at, h * 180.f / kPi + c.args[3], c.args[4], c.args[5]);
        Log("Test: drop %d (%s) at %.2f %.2f %.2f: %s", kind,
            kind >= 0 && kind < static_cast<int>(g_dropper.kinds.size()) ? g_dropper.kinds[kind].label.c_str() : "?", at.x, at.y, at.z,
            ok ? "placed" : "failed");
        return;
    }
    case Kind::DropClear:
        g_dropper.Clear(g_api, "test");
        return;
    case Kind::SaveGame: {
        uint32_t r = TestSaveGame(c.count, c.name == "raw");
        Log("Test: saved in slot %d%s: %s", c.count, c.name == "raw" ? " (GTA's save alone)" : "", (r & 0xFF) == 0 ? "saved" : "FAILED");
        return;
    }
    case Kind::DropLog: {
        for (const dropper::Placed& p : g_dropper.placed) {
            bool live = p.object && CPools::GetObject(p.ref) == p.object;
            Log("Test: placed %s at %.2f %.2f %.2f, area %d, %s", g_dropper.kinds[p.kind].label.c_str(), p.basis.pos.x, p.basis.pos.y, p.basis.pos.z,
                live ? p.object->m_nAreaCode : p.area, live ? "in GTA's world" : "NOT in GTA's world");
        }
        int ours = 0;
        for (int i = 0; CPools::ms_pObjectPool && i < CPools::ms_pObjectPool->m_nSize; i++) {
            CObject* o = CPools::ms_pObjectPool->GetAt(i);
            if (o && g_dropper.IsOurModel(o->m_nModelIndex)) ours++;
        }
        Log("Test: %zu placed, %d objects of our models in GTA's pool", g_dropper.placed.size(), ours);
        return;
    }
    case Kind::Weapon: {
        auto type = static_cast<eWeaponType>(static_cast<int>(c.args[0]));
        if (CWeaponInfo* wi = CWeaponInfo::GetWeaponInfo(type, 1); wi && wi->m_nModelId > 0) {
            CStreaming::RequestModel(wi->m_nModelId, 2);
            CStreaming::LoadAllRequestedModels(false);
        }
        ped->GiveWeapon(type, static_cast<unsigned int>(c.args[1]), false);
        ped->SetCurrentWeapon(type);
        if (ped->m_pPlayerData) ped->m_pPlayerData->m_nChosenWeapon = ped->m_nSelectedWepSlot;
        Log("Test: weapon %d (slot %d), ammo %u", static_cast<int>(type), ped->m_nSelectedWepSlot, ped->m_aWeapons[ped->m_nSelectedWepSlot].m_nAmmoTotal);
        return;
    }
    case Kind::Despawn: {
        if(g_replay.active) { FinishTest("despawn during replay is not supported"); return; }
        for(int ref:g_test.peds) if(auto* p=CPools::GetPed(ref)) CPopulation::RemovePed(p);
        g_test.peds.clear();
        if(auto* car=g_test.lastCar;car && CPools::ms_pVehiclePool->IsObjectValid(car)) {
            if(g_test.driven==car)g_test.driven=nullptr;
            if(g_test.cruise==car)g_test.cruise=nullptr;
            CWorld::Remove(car); delete car;
        }
        g_test.lastCar=nullptr;
        Log("Test: despawned test actors"); return;
    }
    case Kind::Ped: {
        int model = static_cast<int>(c.args[0]);
        CStreaming::RequestModel(model, 2);
        CStreaming::LoadAllRequestedModels(false);
        CVector feet, forward;
        TestSubject(ped, feet, forward);
        CVector at = feet + forward * c.args[1] + Cross(CVector(0.f, 0.f, 1.f), forward) * c.args[2];
        bool found = false;
        float ground = CWorld::FindGroundZFor3DCoord(at.x, at.y, feet.z + 3.f, &found, nullptr);
        at.z = (found ? ground : feet.z) + 1.f;
        CPed* p = CPopulation::AddPed(PED_TYPE_CIVMALE, static_cast<unsigned int>(model), at, false);
        if (p) g_test.peds.push_back(CPools::GetPedRef(p));
        Log("Test: ped %d at %.1f %.1f %.1f%s", model, at.x, at.y, at.z, p ? "" : " FAILED");
        return;
    }
    case Kind::Driver: { // a ped at the wheel of the last car made (pedlog follows it)
        CVehicle* car = g_test.lastCar;
        CPed* p = car && CPools::ms_pVehiclePool->IsObjectValid(car) ? CPopulation::AddPedInCar(car, true, -1, 0, true, false) : nullptr;
        if (p) {
            g_test.peds.push_back(CPools::GetPedRef(p));
            car->m_eDoorLock = DOORLOCK_LOCKED; // he stays in (he got out and walked off before the shots)
            p->bStayInCarOnJack = true, p->bDontDragMeOutCar = true;
            // The shot's own line test, before he can react (GTA's AI gets him out
            // as soon as a gun points at him): from 3 m in front of the windshield
            // (and from behind, through the back window) at his chest.
            if (car->m_matrix) {
                for (int k = 0; k < 3; k++) { // through the windshield, the back window, the door low down (that one stops at the car)
                    RwV3d b{};
                    p->GetBonePosition(b, k == 2 ? 1 : 4, true); // his upper chest, or his hips
                    CVector chest(b.x, b.y, b.z);
                    CVector from = k == 2 ? chest + car->m_matrix->GetRight() * -3.f : chest + car->m_matrix->GetForward() * (k ? -4.f : 3.f) + CVector(0.f, 0.f, 0.15f);
                    CColPoint hit{};
                    CEntity* victim = nullptr;
                    CWorld::bIncludeDeadPeds = true, CWorld::bIncludeCarTyres = true, CWorld::bIncludeBikers = true;
                    bool any = CWorld::ProcessLineOfSight(from, chest, hit, victim, true, true, true, true, true, false, false, true);
                    CEntity* lineHit = victim;
                    CVector past = from + (chest - from) * 2.f; // a bullet goes on past his chest
                    if (any && victim && victim->m_nType == ENTITY_TYPE_VEHICLE && !CWeapon::CheckForShootingVehicleOccupant(&victim, &hit, WEAPONTYPE_DESERT_EAGLE, from, past) &&
                        victim == lineHit)
                        ShotIntoOccupant(static_cast<CVehicle*>(lineHit), from, past, hit, victim);
                    CWorld::bIncludeDeadPeds = false, CWorld::bIncludeCarTyres = false, CWorld::bIncludeBikers = false;
                    Log("Test: a shot %s at the driver: the line hit %s (surface %d, piece %d, %.2f m before his chest), the shot goes to %s",
                        k == 2 ? "through the door at his hips" : k ? "through the back window" : "through the windshield",
                        !lineHit ? "nothing" : lineHit->m_nType == ENTITY_TYPE_VEHICLE ? "the car" : lineHit == p ? "the driver" : "something else",
                        hit.m_nSurfaceTypeB, hit.m_nPieceTypeB, (chest - hit.m_vecPoint).Magnitude(),
                        victim == p ? "THE DRIVER" : victim == lineHit ? "the same" : "something else");
                }
            }
        }
        Log("Test: driver %s", p ? "seated" : "FAILED (no car?)");
        return;
    }
    case Kind::PedLog:
        for (int ref : g_test.peds) {
            CPed* p = CPools::GetPed(ref);
            std::string pose;
            if (p && p->m_pRwClump) { // where, shown or not, and its most blended animation (replays pose these)
                CAnimBlendAssociation* top = nullptr;
                for (CAnimBlendAssociation* a = RpAnimBlendClumpGetFirstAssociation(p->m_pRwClump); a; a = RpAnimBlendGetNextAssociation(a))
                    if (!top || a->m_fBlendAmount > top->m_fBlendAmount) top = a;
                char cell[160];
                snprintf(cell, sizeof cell, " at %.1f %.1f %.1f, %s, animation %d/%d at %.2f s (blend %.2f)", p->GetPosition().x, p->GetPosition().y,
                         p->GetPosition().z, p->bIsVisible ? "shown" : "HIDDEN", top ? top->m_nAnimGroup : -1, top ? top->m_nAnimId : -1,
                         top ? top->m_fCurrentTime : 0.f, top ? top->m_fBlendAmount : 0.f);
                pose = cell;
            }
            Log("Test: ped %d %s, health %.0f%s", ref, p ? (p->IsAlive() ? "alive" : "dead") : "gone", p ? p->m_fHealth : 0.f, pose.c_str());
        }
        return;
    case Kind::Gesture:
        g_kit.choice[static_cast<int>(c.args[1])] = static_cast<int>(c.args[0]) + 1;
        Log("Test: gesture case id=%d slot=%d", static_cast<int>(c.args[0]), static_cast<int>(c.args[1]));
        return;
    case Kind::CheckGesture: {
        SkCharacterState native{};
        const int expected = static_cast<int>(c.args[0]);
        const bool ok = g_skate.active && g_api.character_state(g_session, &native) == 0 && native.gesture == expected;
        Log("Test: gesture check expected=%d actual=%d state=%u board=%u stage=%d owner=%d %s",
            expected,native.gesture,native.state,native.board_held,native.stage,native.hands,ok ? "PASS" : "FAIL");
        if (!ok) FinishTest("gesture assertion failed");
        return;
    }
    case Kind::AimHold:
        g_aim.testButtons = c.buttons;
        g_aim.testRight[0] = c.right[0];
        g_aim.testRight[1] = c.right[1];
        g_aim.testLeft[0] = c.left[0];
        g_aim.testLeft[1] = c.left[1];
        Log("Test: aim pad %04x, right stick %d %d, left stick %d %d", c.buttons, c.right[0], c.right[1], c.left[0], c.left[1]);
        return;
    case Kind::DropKey:
        g_drop.testButtons = c.buttons;
        g_drop.testLeft[0] = c.left[0];
        g_drop.testLeft[1] = c.left[1];
        // LB alone stays held a second, for a photo of the hint it shows.
        g_drop.testFrames = c.count > 0 ? c.count : c.buttons == XINPUT_GAMEPAD_LEFT_SHOULDER ? 60 : 2;
        g_test.running = &c;
        g_test.left = c.count > 0 ? c.count + 3 : c.buttons == XINPUT_GAMEPAD_LEFT_SHOULDER ? 20 : 5; // then a screen while it's still held
        return;
    case Kind::Option: {
        int i = static_cast<int>(c.args[0]), v = static_cast<int>(c.args[1]);
        if (i >= kMenuOptions || v >= g_menuOptions[i].count) {
            Log("Test: option %d %d doesn't exist", i, v);
            return;
        }
        if (g_test.menuSaved[i] < 0) g_test.menuSaved[i] = g_menuOptions[i].value; // put back at the end
        g_menuOptions[i].value = v;
        OnMenuOption(i, v);
        Log("Test: option %s = %d", g_menuOptions[i].label, v);
        return;
    }
    case Kind::Wanted: {
        g_test.wanted = static_cast<int>(c.args[0]);
        CWanted::SetMaximumWantedLevel(g_test.wanted > 0 ? 6 : 0);
        if (CWanted* wanted = FindPlayerWanted()) wanted->CheatWantedLevel(g_test.wanted);
        Log("Test: wanted level %d", g_test.wanted);
        return;
    }
    case Kind::DumpWorld: { // the collision a skater here would get, for offline checks (skate-ffi smooth tests)
        CVector at = FindPlayerPed()->GetPosition();
        CStreaming::LoadSceneCollision(&at);
        std::vector<float> tris;
        int entities = GatherWorld(at, at.z, g_cfg.worldRadius, tris);
        std::wstring path = g_test.outDir + L"\\" + std::wstring(c.name.begin(), c.name.end()) + L".tris";
        std::ofstream f(path, std::ios::binary);
        uint32_t count = static_cast<uint32_t>(tris.size() / 9);
        float centre[3] = {at.x, at.y, at.z};
        f.write("SKTRIS01", 8);
        f.write(reinterpret_cast<const char*>(centre), sizeof centre);
        f.write(reinterpret_cast<const char*>(&count), sizeof count);
        f.write(reinterpret_cast<const char*>(tris.data()), static_cast<std::streamsize>(tris.size() * sizeof(float)));
        Log("Test: dumpworld %s: %u triangles from %d entities (%d not streamed in) around %.1f %.1f %.1f", Utf8(path).c_str(), count,
            entities, g_unloaded, at.x, at.y, at.z);
        return;
    }
    case Kind::Screen: {
        g_test.running = &c;
        g_test.screenDue = true;
        g_test.grabbed = false;
        g_test.grabError.clear();
        int width = 1280, height = static_cast<int>(width * SCREEN_HEIGHT / std::fmax(1.f, SCREEN_WIDTH));
        g_test.sheet.Begin(1, 1, width, height);
        return;
    }
    case Kind::Load: // done from the main menu
        return;
    case Kind::Place: {
        if (g_skate.active) Stop("test: placing CJ", true);
        // Out of any interior first, as walking out of the door would (a
        // save starts CJ inside his house), or the outside never streams in.
        if (CGame::currArea != 0 || ped->m_nAreaCode != 0) {
            CGame::currArea = 0;
            ped->m_nAreaCode = 0;
            ped->m_pEnex = nullptr;
            CEntryExitManager::ms_entryExitStackPosn = 0;
            CStreaming::RemoveBuildingsNotInArea(0);
            CTimeCycle::StopExtraColour(false);
            Log("Test: CJ left the interior");
        }
        CVector at(c.args[0], c.args[1], c.args[2]);
        CStreaming::LoadScene(&at); // models and collision there, right away
        if (c.ground) {
            bool found = false;
            float ground = CWorld::FindGroundZFor3DCoord(at.x, at.y, 1000.f, &found, nullptr);
            at.z = found ? ground + g_cfg.feetOffset : 50.f;
            if (!found) Log("Test: no ground found at %.1f %.1f", at.x, at.y);
        }
        ped->Teleport(at, false);
        float heading = c.args[3] * kPi / 180.f;
        ped->SetHeading(heading);
        ped->m_fHeadingCurrent = heading;
        ped->m_fHeadingGoal = heading;
        Log("Test: CJ placed at %.2f %.2f %.2f, heading %.0f", at.x, at.y, at.z, c.args[3]);
        g_test.running = &c;
        g_test.left = 30; // frames to settle
        return;
    }
    case Kind::Clock:
        CClock::SetGameClock(static_cast<unsigned char>(c.args[0]), static_cast<unsigned char>(c.args[1]), 0);
        CClock::ms_nMillisecondsPerGameMinute = 1000000; // and hold it there
        return;
    case Kind::Weather:
        CWeather::ForceWeatherNow(static_cast<short>(c.args[0]));
        return;
    case Kind::Tuning:
        g_cfg.elbowFollow = c.args[0];
        g_cfg.shoulderFollow = c.args[1];
        if (g_rig.ready) Check(g_api.rig_tuning(g_session, g_cfg.elbowFollow, g_cfg.shoulderFollow), "sk_rig_tuning");
        Log("Test: tuning elbow %.2f shoulder %.2f", c.args[0], c.args[1]);
        return;
    case Kind::Env:
        SetEnvironmentVariableA(c.name.c_str(), std::to_string(c.args[0]).c_str());
        Log("Test: %s = %g", c.name.c_str(), c.args[0]);
        if (c.name == "SK_XRAY_SHOW") g_xrayTestShow = c.args[0] != 0.f; // Hall of Meat's X-ray held on, for photos
        return;
    case Kind::Wait:
        if (c.count > 0) {
            g_test.running = &c;
            g_test.left = c.count;
        }
        return;
    case Kind::Skate:
        if (!g_skate.active) Start(ped);
        if (!g_skate.active) FinishTest("skating did not start");
        return;
    case Kind::Unskate:
        Stop("test: unskate", true);
        return;
    case Kind::Restart: // the next command waits until the engine is ready (TestFrame)
        RestartEngine();
        return;
    case Kind::Car: {
        int model = static_cast<int>(c.args[0]);
        CStreaming::RequestModel(model, 0);
        CStreaming::LoadAllRequestedModels(false);
        CVector feet, forward;
        TestSubject(ped, feet, forward);
        CVector at = feet + forward * c.args[1] + Cross(CVector(0.f, 0.f, 1.f), forward) * c.args[2];
        bool found = false;
        float ground = CWorld::FindGroundZFor3DCoord(at.x, at.y, feet.z + 3.f, &found, nullptr);
        at.z = (found ? ground : feet.z) + 1.f;
        CVector toward = Normalised(CVector(feet.x - at.x, feet.y - at.y, 0.f), forward * -1.f);
        auto* car = new CAutomobile(model, MISSION_VEHICLE, true);
        car->SetPosn(at);
        car->SetHeading(std::atan2(-toward.x, toward.y)); // SA heading 0 faces +Y
        car->m_nStatus = STATUS_ABANDONED;
        car->m_vecMoveSpeed = toward * (std::fabs(c.args[3]) / 50.f); // a negative speed: one push, then it rolls freely
        CWorld::Add(car);
        g_test.lastCar = car;
        Log("Test: car %d at %.1f %.1f %.1f rolling at %.0f m/s%s", model, at.x, at.y, at.z, std::fabs(c.args[3]),
            c.args[3] < 0.f ? " (free)" : "");
        if (c.args[3] > 0.f) {
            g_test.cruise = car;
            g_test.cruiseSpeed = car->m_vecMoveSpeed;
            g_test.cruiseHits = g_skate.hits;
            g_test.cruiseLeft = 2.f * c.args[1] / c.args[3] + 1.f;
        }
        return;
    }
    case Kind::TowCar: { // parked ahead, facing the way he's going
        int model = static_cast<int>(c.args[0]);
        CStreaming::RequestModel(model, 0);
        CStreaming::LoadAllRequestedModels(false);
        CVector feet, forward;
        TestSubject(ped, feet, forward);
        CVector at = feet + forward * c.args[1] + Cross(CVector(0.f, 0.f, 1.f), forward) * c.args[2];
        bool found = false;
        float ground = CWorld::FindGroundZFor3DCoord(at.x, at.y, feet.z + 3.f, &found, nullptr);
        at.z = (found ? ground : feet.z) + 1.f;
        auto* car = new CAutomobile(model, MISSION_VEHICLE, true);
        car->SetPosn(at);
        g_test.driveHeading = std::atan2(-forward.x, forward.y) + (c.args[3] != 0.f ? kPi : 0.f); // 4th value: turned round
        car->SetHeading(g_test.driveHeading);
        car->m_nStatus = STATUS_ABANDONED;
        CWorld::Add(car);
        g_test.lastCar = car;
        g_test.driven = car;
        g_test.driveSpeed = g_test.driveTarget = g_test.driveAccel = g_test.driveTurn = 0.f;
        Log("Test: tow car %d at %.1f %.1f %.1f facing %.2f", model, at.x, at.y, at.z, g_test.driveHeading);
        return;
    }
    case Kind::Roll: { // the board brought up to speed along its own length (negative: the other way, fakie), by the tow for 1 s
        const float* r = g_skate.pose.root;
        g_test.rollAlong = Normalised(CVector(r[0], r[1], 0.f), CVector(1.f, 0.f, 0.f)) * c.args[0];
        g_test.rollLeft = 1.f;
        Log("Test: rolling at %.1f m/s along the board", c.args[0]);
        return;
    }
    case Kind::Replay: {
        Replay& r = g_replay;
        if (c.name == "open") {
            OpenReplay();
            if (!r.active) FinishTest("the replay didn't open");
        } else if (c.name == "close") {
            CloseReplay("test");
            r.test = false;
        } else if (!r.active) {
            FinishTest("a replay command with no replay open");
        } else if (c.name == "play" || c.name == "pause") {
            r.playing = c.name == "play", r.test = false;
        } else if (c.name == "camera") {
            LoadReplayCameras(std::clamp(static_cast<int>(c.args[0]), 0, 7)); // kReplayCams - 1 (below)
        } else if (c.name == "seek") {
            float t = c.args[0] < 0.f ? static_cast<float>(r.span - 1) + c.args[0] / g_replayPeriod : c.args[0] / g_replayPeriod; // < 0: s before the end
            r.t = std::fmin(std::fmax(t, 0.f), static_cast<float>(r.span - 1));
        } else if (c.name == "speed") {
            r.speed = c.args[0], r.test = true, r.playing = false;
        } else {
            ReplayTestCommand(c.name, c.args[0]);
        }
        Log("Test: replay %s %g (at %.1f s of %.1f, camera %d)", c.name.c_str(), c.args[0], r.t * g_replayPeriod, r.span * g_replayPeriod, ReplayCameraNow());
        const ReplayFrame *fa, *fb;
        float fw;
        CamPose cp;
        if (r.active && ReplayCameraPose(cp) && ReplayFramesAt(ReplayTick(), fa, fb, fw)) { // where the camera is against him
            CVector cj(fa->ped[9], fa->ped[10], fa->ped[11]), fwd(fa->ped[3], fa->ped[4], 0.f), d = cj - cp.pos;
            fwd = Normalised(fwd, CVector(0.f, 1.f, 0.f));
            CVector left = Cross(CVector(0.f, 0.f, 1.f), fwd), rel = cp.pos - cj;
            float off = std::acos(std::fmin(1.f, std::fmax(-1.f, Dot(Normalised(d, cp.fwd), cp.fwd)))) * 180.f / kPi;
            Log("Test:   camera %.1f m from him (%+.1f ahead %+.1f left %+.1f up of his facing), looks %.0f deg off him, fov %.0f", d.Magnitude(),
                Dot(rel, fwd), Dot(rel, left), rel.z, off, cp.fov);
        }
        return;
    }
    case Kind::Skill:
        CStats::SetStatValue(static_cast<unsigned short>(c.args[0]), c.args[1]);
        Log("Test: stat %d set to %.0f", static_cast<int>(c.args[0]), c.args[1]);
        // Test-only body comparison; never write a save or rebuild a live rig.
        if ((c.args[0] == 21 || c.args[0] == 23) && !g_skate.active) {
            if (auto* player = FindPlayerPed(-1)) CClothes::RebuildPlayer(player, false);
            // The allocator may reuse a clump address for the rebuilt body.
            g_rig.ready = false;
            g_rig.clump = nullptr;
        }
        return;
    case Kind::GtaAnim: { // GTA's own animation held on CJ (on foot): a reference pose; pedRenderEvent logs the guns' roll
        CPlayerPed* p = FindPlayerPed(-1);
        static CAnimBlendAssociation* previous = nullptr; // the last reference: gone at once (partial ones would mix)
        if (previous && p && p->m_pRwClump) {
            for (CAnimBlendAssociation* a = RpAnimBlendClumpGetFirstAssociation(p->m_pRwClump); a; a = RpAnimBlendGetNextAssociation(a)) {
                if (a == previous) a->m_bFreezeLastFrame = 1, a->m_fBlendAmount = 0.f, a->m_fBlendDelta = -1000.f;
            }
        }
        CAnimBlendAssociation* anim = p && p->m_pRwClump ? CAnimManager::BlendAnimation(p->m_pRwClump, static_cast<int>(c.args[0]), static_cast<int>(c.args[1]), 1000.f) : nullptr;
        if (anim && anim == previous) anim->m_bFreezeLastFrame = 0, anim->m_fBlendDelta = 0.f;
        previous = anim;
        if (anim) {
            anim->m_fBlendAmount = 1.f;
            anim->SetCurrentTime(c.args[2]);
            anim->m_fSpeed = 0.001f; // creeping: frozen at 0, GTA skips posing him and the capture reads back the last drawn pose
        }
        g_gtaPoseFrames = anim ? 1 : 0; // counts up while held (until the test ends): measured at 20, drawn for the photos
        g_gtaRefGroup = static_cast<int>(c.args[0]), g_gtaRefId = static_cast<int>(c.args[1]), g_gtaRefTime = c.args[2];
        Log("Test: GTA animation group %d id %d at %.2f s: %s (%.2f s long)", static_cast<int>(c.args[0]), static_cast<int>(c.args[1]), c.args[2],
            anim ? "held" : "NOT FOUND", anim && anim->m_pHierarchy ? anim->m_pHierarchy->m_fTotalTime : 0.f);
        return;
    }
    case Kind::Drive:
        g_test.driveTarget = c.args[0];
        g_test.driveAccel = std::fabs(c.args[1]);
        g_test.driveTurn = c.args[2];
        Log("Test: the tow car drives to %.1f m/s at %.1f m/s^2, turning %.2f rad/s", c.args[0], c.args[1], c.args[2]);
        return;
    case Kind::Respawn: {
        if (!g_skate.active) {
            FinishTest("respawn while not skating");
            return;
        }
        float at[3] = {c.args[0], c.args[1], c.args[2]};
        Check(g_api.activate(g_session, at, c.args[3] * kPi / 180.f + kPi * 0.5f), "sk_activate");
        Check(g_api.get_pose(g_session, &g_skate.pose), "sk_get_pose");
        PlaceCJ(ped);
        Log("Test: skater respawned at %.1f %.1f %.1f", at[0], at[1], at[2]);
        return;
    }
    case Kind::Pad:
        if (!g_skate.active) {
            FinishTest("pad input while not skating");
            return;
        }
        if (c.count > 0) {
            g_test.running = &c;
            g_test.left = c.count;
        }
        return;
    case Kind::Shoot: {
        if (g_aim.traceArms && ped->m_pRwClump) { // tests: the animations GTA is playing on him (the carry is GTA's pose)
            std::string list;
            char cell[64];
            for (CAnimBlendAssociation* a = RpAnimBlendClumpGetFirstAssociation(ped->m_pRwClump); a; a = RpAnimBlendGetNextAssociation(a)) {
                snprintf(cell, sizeof cell, " [group %u id %d blend %.2f%s t %.2f flags %04X]", a->m_nAnimGroup, a->m_nAnimId, a->m_fBlendAmount,
                         a->m_bPartial ? " partial" : "", a->m_fCurrentTime, a->m_nFlags);
                list += cell;
            }
            Log("Test: GTA's animations on him before %s:%s", c.name.c_str(), list.empty() ? " none" : list.c_str());
        }
        g_test.running = &c;
        g_test.angle = 0;
        g_test.angleFrames = 0;
        g_test.grabbed = false;
        g_test.grabDue = false;
        g_test.grabError.clear();
        int n = static_cast<int>(c.angles.size());
        g_test.sheet.Begin(std::min(n, 3), (n + 2) / 3, kCellWidth, kCellHeight);
        // The game's world holds still too (cars, peds), so a photo is one moment.
        g_test.timeScale = CTimer::ms_fTimeScale;
        CTimer::ms_fTimeScale = 0.f;
        return;
    }
    case Kind::Quit:
        FinishTest("the script quit");
        return;
    }
}

// Each gameplay frame in test mode, before the skater steps.
void TestFrame(CPlayerPed* ped) {
    if (!ped || g_test.done) return;
    Load load = g_load.load(std::memory_order_acquire);
    if (load == Load::Failed) FinishTest("the Skate engine failed to load");
    if (load != Load::Ready) return;
    // Nothing else on the roads, and no police.
    CPopulation::PedDensityMultiplier = 0.f;
    CCarCtrl::CarDensityMultiplier = 0.f;
    CWanted::SetMaximumWantedLevel(g_test.wanted > 0 ? 6 : 0);
    if (g_test.rollLeft > 0.f && g_skate.active) { // `roll`
        g_test.rollLeft -= CTimer::ms_fTimeStep / 50.f;
        const float* r = g_skate.pose.root;
        CVector way = Normalised(g_test.rollAlong, CVector(1.f, 0.f, 0.f));
        float target[3] = {r[12] + g_test.rollAlong.x * 0.2f, r[13] + g_test.rollAlong.y * 0.2f, r[14]};
        float v[3] = {g_test.rollAlong.x, g_test.rollAlong.y, 0.f}, h[3] = {way.x, way.y, 0.f};
        if (g_test.rollLeft > 0.f) Check(g_api.set_tow(g_session, target, v, h, 2.f, 8.f), "sk_set_tow");
        else Check(g_api.set_tow(g_session, nullptr, nullptr, nullptr, 0.f, 0.f), "sk_set_tow");
    }
    if (CVehicle* car = g_test.driven) { // the script's driving: speed, then heading, set each frame
        if (!CPools::ms_pVehiclePool->IsObjectValid(car)) {
            g_test.driven = nullptr;
        } else if (g_test.driveTarget > 0.f || g_test.driveSpeed > 0.f) {
            float dt = CTimer::ms_fTimeStep / 50.f, gap = g_test.driveTarget - g_test.driveSpeed;
            g_test.driveSpeed += std::fmin(std::fmax(gap, -g_test.driveAccel * dt), g_test.driveAccel * dt);
            g_test.driveHeading += g_test.driveTurn * dt;
            CVector at = car->GetPosition();
            car->SetHeading(g_test.driveHeading);
            car->SetPosn(at);
            CVector fwd(-std::sin(g_test.driveHeading), std::cos(g_test.driveHeading), 0.f);
            car->m_vecMoveSpeed.x = fwd.x * g_test.driveSpeed / 50.f;
            car->m_vecMoveSpeed.y = fwd.y * g_test.driveSpeed / 50.f;
            car->m_vecTurnSpeed = CVector(0.f, 0.f, g_test.driveTurn / 50.f);
        }
    }
    if (CVehicle* car = g_test.cruise) {
        g_test.cruiseLeft -= CTimer::ms_fTimeStep / 50.f;
        bool going = CPools::ms_pVehiclePool->IsObjectValid(car) && g_skate.hits == g_test.cruiseHits && g_test.cruiseLeft > 0.f;
        if (going) {
            car->m_vecMoveSpeed.x = g_test.cruiseSpeed.x; // and it falls and bounces as it likes
            car->m_vecMoveSpeed.y = g_test.cruiseSpeed.y;
        } else {
            g_test.cruise = nullptr;
        }
    }
    if (++g_test.gameFrames < kSettleFrames) return;
    using Kind = TestCommand::Kind;
    if (const TestCommand* c = g_test.running) {
        bool finished = true;
        switch (c->kind) {
        case Kind::Place:
        case Kind::Wait:
        case Kind::DropKey:
            finished = --g_test.left <= 0;
            break;
        case Kind::Pad: // TestStep counts it down
            if (!g_skate.active) Log("Test: skating stopped during line %d", c->line);
            finished = !g_skate.active || g_test.left <= 0;
            break;
        case Kind::Shoot:
            finished = ShootFrame(ped);
            break;
        case Kind::MenuTour: // MenuTourFrame runs it while the menu is up
            finished = g_test.menuTour == 0 && !FrontEndMenuManager.m_bMenuActive;
            break;
        case Kind::Screen:
            finished = g_test.grabbed || !g_test.grabError.empty();
            if (finished) {
                wchar_t number[16];
                swprintf(number, 16, L"\\%02d-", ++g_test.shots);
                std::wstring path = g_test.outDir + number + std::wstring(c->name.begin(), c->name.end()) + L".png";
                std::string error = g_test.grabError;
                if (error.empty() && g_test.sheet.Save(path, error)) Log("Test: saved %s", Utf8(path).c_str());
                else Log("Test: screen %s failed: %s", c->name.c_str(), error.c_str());
                if (g_skate.active) { // where the skater is and faces, for comparing photos
                    const float* r = g_skate.pose.root;
                    Log("Test: skater at %.1f %.1f %.1f facing %.0f degrees (state %u)", r[12], r[13], r[14],
                        (std::atan2(-r[5], -r[4]) - kPi * 0.5f) * 180.f / kPi, g_sfx.last.state);
                }
                if (CVehicle* car = g_test.lastCar; car && CPools::ms_pVehiclePool->IsObjectValid(car)) {
                    const CVector& p = car->GetPosition();
                    Log("Test: last car at %.1f %.1f %.1f, %.1f m/s", p.x, p.y, p.z, car->m_vecMoveSpeed.Magnitude() * 50.f);
                }
            }
            break;
        default:
            break;
        }
        if (!finished) return;
        g_test.running = nullptr;
    }
    while (!g_test.running && !g_test.done) {
        if (g_test.next >= g_test.commands.size()) {
            FinishTest("the script ended");
            return;
        }
        StartCommand(g_test.commands[g_test.next++], ped);
        if (g_load.load(std::memory_order_acquire) != Load::Ready) return; // a restart: wait for the new engine
    }
    // A shot aims its first angle on the frame it starts.
    if (g_test.running && g_test.running->kind == Kind::Shoot && g_test.angleFrames == 0) ShootFrame(ped);
}

// The skater's steps in test mode: in game time (as sk_update would) while a
// pad command runs, none otherwise, so he holds still for photos.
int TestStep() {
    const TestCommand* c = g_test.running;
    if (!c || c->kind != TestCommand::Kind::Pad || g_test.left <= 0) {
        g_test.stepTime = 0.f;
        return 0;
    }
    if (c->freerun) {
        g_test.left--;
        return g_api.update_async(g_session, CTimer::ms_fTimeStep / 50.f);
    }
    SkControls in{c->buttons, {c->triggers[0], c->triggers[1]}, {c->left[0], c->left[1]}, {c->right[0], c->right[1]}};
    float period = g_api.period(g_session);
    if (period <= 0.f) return -1;
    g_test.stepTime += CTimer::ms_fTimeStep / 50.f;
    int total = 0;
    while (g_test.left > 0 && g_test.stepTime >= period) {
        int steps = g_api.step(g_session, &in);
        if (steps < 0) return steps;
        total += steps;
        g_test.left--;
        g_test.stepTime -= period;
    }
    return total;
}

// What the menu does when a save is picked (gta-reversed's
// CMenuManager::SimulateGameLoad); the frontend loads it on its next frame.
// The screen is written last, so the menu never acts on half of it.
void RequestSaveLoad(int slot) {
    FrontEndMenuManager.m_bShutDownFrontEndRequested = false; // m_bDontDrawFrontEnd
    FrontEndMenuManager.m_nSelectedSaveGame = static_cast<char>(slot - 1);
    CGame::bMissionPackGame = 0;
    FrontEndMenuManager.field_1B3C = 1; // m_CurrentlyLoading
    std::atomic_thread_fence(std::memory_order_seq_cst);
    FrontEndMenuManager.m_nCurrentMenuPage = 13; // SCREEN_LOAD_FIRST_SAVE
    Log("Test: loading save slot %d", slot);
}

// Test mode, off the game thread: skips the intro movies, loads the script's
// save once the main menu is up, and makes sure the game ends.
void TestWatchdog() {
    ULONGLONG started = GetTickCount64(), menuSince = 0;
    bool loadRequested = false;
    int lastState = -1;
    for (;;) {
        Sleep(50);
        ULONGLONG now = GetTickCount64();
        int state = gGameState;
        if (state != lastState) {
            DWORD pid = 0;
            if (HWND fg = GetForegroundWindow()) GetWindowThreadProcessId(fg, &pid);
            Log("Test: game state %d (menu active %d, textures %d, in front %d)", state,
                FrontEndMenuManager.m_bMenuActive, FrontEndMenuManager.m_bTexturesLoaded, pid == GetCurrentProcessId());
            lastState = state;
        }
        if (state == 2) gGameState = 3;      // playing Logo.mpg: on to the title movie
        else if (state == 4) gGameState = 5; // playing GTAtitles.mpg: on to the menu
        if (state == 7 && !loadRequested && FrontEndMenuManager.m_bMenuActive && FrontEndMenuManager.m_bTexturesLoaded) {
            if (!menuSince) {
                menuSince = now;
            } else if (now - menuSince > 1000) {
                loadRequested = true;
                if (g_test.loadSlot > 0) RequestSaveLoad(g_test.loadSlot);
                else Log("Test: the script loads no save; waiting for one to be loaded");
            }
        }
        if (now - started > kTestTimeoutMs) FinishTest("timed out");
        ULONGLONG quitAt = g_test.quitAt;
        if (quitAt && now - quitAt > 20000) {
            Log("Test: the game did not quit; ending it");
            TerminateProcess(GetCurrentProcess(), 0);
        }
    }
}

// -sktest [script]: reads the script, clears old photos and starts the
// watchdog. Without the switch, nothing here runs.
void StartTestMode() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring script;
    bool wanted = false;
    for (int i = 1; argv && i < argc; i++) {
        if (_wcsicmp(argv[i], L"-sktest") != 0) continue;
        wanted = true;
        script = i + 1 < argc && argv[i + 1][0] != L'-' ? argv[i + 1] : g_dir + L"\\SanAnskateas-test.txt";
    }
    if (argv) LocalFree(argv);
    if (!wanted) return;
    std::ifstream file(script, std::ios::binary);
    std::stringstream text;
    text << file.rdbuf();
    std::string error = file ? "" : "cannot read it";
    if (error.empty()) ParseTestScript(text.str(), g_test.commands, error);
    if (!error.empty()) {
        Log("Test mode: cannot use %s: %s", Utf8(script).c_str(), error.c_str());
        TerminateProcess(GetCurrentProcess(), 1);
    }
    for (const TestCommand& c : g_test.commands) {
        if (c.kind == TestCommand::Kind::Load && !g_test.loadSlot) g_test.loadSlot = c.count;
    }
    g_test.outDir = g_dir + L"\\SanAnskateas-test";
    CreateDirectoryW(g_test.outDir.c_str(), nullptr);
    WIN32_FIND_DATAW found;
    HANDLE h = FindFirstFileW((g_test.outDir + L"\\*.png").c_str(), &found);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            DeleteFileW((g_test.outDir + L"\\" + found.cFileName).c_str());
        } while (FindNextFileW(h, &found));
        FindClose(h);
    }
    g_test.enabled = true;
    g_logSounds = true;
    Log("Test mode: %zu commands from %s", g_test.commands.size(), Utf8(script).c_str());
    std::thread(TestWatchdog).detach();
}

// ------------------------------------------------------------------ aiming

// Riding, in the air or grinding: where he can aim (user: anywhere on the
// board; not bailing or walking).
bool OnBoardState(uint32_t s) {
    return (s >= 100 && s <= 105) || (s >= 200 && s <= 202) || (s >= 400 && s <= 405);
}

// A gun he can aim on the board (user: any gun he carries): weapon slots
// 2-7 (handguns, shotguns, SMGs, assault rifles, rifles, heavy), with ammo.
bool IsGun(CPed* ped, const CWeapon& w) {
    if (w.m_eWeaponType == WEAPONTYPE_UNARMED) return false;
    CWeaponInfo* wi = CWeaponInfo::GetWeaponInfo(w.m_eWeaponType, ped->GetWeaponSkill(w.m_eWeaponType));
    // Also the thrown ones (slot 8, user 2026-10-11) and the detonator (its
    // satchels' trigger: GTA's own Fire sets them off).
    bool usable = (wi && wi->m_nSlot >= 2 && wi->m_nSlot <= 7) || Throwable(static_cast<int>(w.m_eWeaponType)) ||
                  w.m_eWeaponType == WEAPONTYPE_DETONATOR;
    return wi && usable && (w.m_nAmmoTotal > 0 || w.m_nAmmoInClip > 0);
}

// D-pad left/right (without LB): the previous/next gun he carries, or fists.
// Skitching: only the ones a free hand can use (SkitchWeaponOk).
void CycleWeapon(CPlayerPed* ped, int step) {
    int slot = ped->m_nSelectedWepSlot;
    for (int i = 0; i < 13; i++) {
        slot = (slot + step + 13) % 13;
        const CWeapon& w = ped->m_aWeapons[slot];
        if (slot == 0 || (IsGun(ped, w) && (!g_skitch.holding || SkitchWeaponOk(static_cast<int>(w.m_eWeaponType))))) break;
    }
    if (slot == ped->m_nSelectedWepSlot) return;
    ped->SetCurrentWeapon(slot);
    if (ped->m_pPlayerData) ped->m_pPlayerData->m_nChosenWeapon = static_cast<unsigned char>(slot); // or the game switches back
    Log("Aim: switched to weapon %d (slot %d)", static_cast<int>(ped->m_aWeapons[slot].m_eWeaponType), slot);
}

// Grabbing a car with a two-handed weapon out: the nearest one-handed gun he
// carries in the D-pad's order (either way round), or fists (user
// 2026-10-13). Letting go doesn't switch back; they can be picked again.
void SkitchWeapon(CPlayerPed* ped) {
    if (!ped) return;
    const CWeapon& now = ped->m_aWeapons[ped->m_nSelectedWepSlot];
    if (!IsGun(ped, now) || SkitchWeaponOk(static_cast<int>(now.m_eWeaponType))) return;
    auto oneHandedGun = [&](int slot) {
        const CWeapon& w = ped->m_aWeapons[slot];
        int type = static_cast<int>(w.m_eWeaponType);
        return IsGun(ped, w) && SkitchWeaponOk(type) && !Throwable(type) && type != WEAPONTYPE_DETONATOR;
    };
    int from = ped->m_nSelectedWepSlot, pick = 0;
    for (int d = 1; d <= 6 && !pick; d++) {
        if (oneHandedGun((from + d) % 13)) pick = (from + d) % 13;
        else if (oneHandedGun((from - d + 13) % 13)) pick = (from - d + 13) % 13;
    }
    ped->SetCurrentWeapon(pick);
    if (ped->m_pPlayerData) ped->m_pPlayerData->m_nChosenWeapon = static_cast<unsigned char>(pick);
    Log("Skitch: weapon %d needs both hands: switched to weapon %d (slot %d)", static_cast<int>(now.m_eWeaponType),
        static_cast<int>(ped->m_aWeapons[pick].m_eWeaponType), pick);
}

bool ReadAimPad(XINPUT_GAMEPAD& out) {
    out = XINPUT_GAMEPAD{};
    if (g_aim.test) {
        out.wButtons = g_aim.testButtons;
        out.sThumbRX = g_aim.testRight[0];
        out.sThumbRY = g_aim.testRight[1];
        out.sThumbLX = g_aim.testLeft[0];
        out.sThumbLY = g_aim.testLeft[1];
        return true;
    }
    int c = g_api.controller(g_session);
    XINPUT_STATE s{};
    if (c < 0 || XInputGetState(static_cast<DWORD>(c), &s) != ERROR_SUCCESS) return false;
    out = s.Gamepad;
    return true;
}

// The camera the player sees (ours while skating), as unit axes.
void AimCamera(CVector& pos, CVector& fwd, CVector& right, CVector& up) {
    const CCam& cam = TheCamera.m_aCams[TheCamera.m_nActiveCam];
    pos = cam.m_vecSource;
    fwd = Normalised(cam.m_vecFront, CVector(0.f, 1.f, 0.f));
    right = Normalised(Cross(fwd, cam.m_vecUp), CVector(1.f, 0.f, 0.f));
    up = Normalised(Cross(right, fwd), CVector(0.f, 0.f, 1.f));
}

CVector Chest(CPed* p) {
    RwV3d v{0.f, 0.f, 0.f};
    p->GetBonePosition(v, 3, false); // BONE_SPINE1, where GTA marks a target
    return CVector(v.x, v.y, v.z);
}

CPed* AimTarget() {
    if (g_aim.targetRef < 0) return nullptr;
    CPed* t = CPools::GetPed(g_aim.targetRef);
    return t && t->IsAlive() && t->m_fHealth > 0.f ? t : nullptr;
}

// Lock-on range: the gun's own targeting range, kept 15-45 m ("if close by").
float AimRange(CPed* ped, const CWeapon& w) {
    CWeaponInfo* wi = CWeaponInfo::GetWeaponInfo(w.m_eWeaponType, ped->GetWeaponSkill(w.m_eWeaponType));
    return std::fmin(std::fmax(wi ? wi->m_fTargetRange : 30.f, 15.f), 45.f);
}

bool Targetable(CPlayerPed* cj, CPed* p, const CVector& cam, float range) {
    // People in cars and on bikes are never locked on (user 2026-10-13); they're shot by free aim.
    if (!p || p == cj || !p->IsAlive() || p->m_fHealth <= 0.f || p->bInVehicle) return false;
    CVector c = Chest(p);
    if ((c - cj->GetPosition()).Magnitude() > range) return false;
    return CWorld::GetIsLineOfSightClear(cam, c, true, false, false, true, false, false, false);
}

// The ped nearest the aim line within maxAngle (radians), nearer ones first.
CPed* FindTarget(CPlayerPed* cj, const CVector& cam, const CVector& dir, float maxAngle, float range) {
    CPed* best = nullptr;
    float bestScore = 1e9f, cosMax = std::cos(maxAngle);
    bool skipDropped = g_aim.droppedRef >= 0 && GetTickCount64() < g_aim.droppedUntil;
    for (int i = 0; i < CPools::ms_pPedPool->m_nSize; i++) {
        CPed* p = CPools::ms_pPedPool->GetAt(i);
        if (!p || p == cj || (skipDropped && CPools::GetPedRef(p) == g_aim.droppedRef)) continue;
        CVector to = Chest(p) - cam;
        float d = to.Magnitude();
        if (d < 0.5f) continue;
        float c = Dot(to, dir) / d;
        if (c < cosMax || !Targetable(cj, p, cam, range)) continue;
        // How far off the line and how far away count alike, each as a part
        // of its limit: a near target wins unless it's well off the line
        // (user 2026-10-11: by angle alone, with 0.002 rad a metre, a ped 30 m
        // out locked before one 10 m out a few degrees to the side).
        float score = std::acos(std::fmin(c, 1.f)) / maxAngle + d / range;
        if (score < bestScore) bestScore = score, best = p;
    }
    return best;
}

// The camera's screen, measured with GTA's own projection (any FOV, aspect
// or widescreen fix): the pixel straight ahead and pixels per unit of
// tangent, to turn crosshair pixels into rays and back.
struct ScreenRay {
    CVector cam, fwd, right, up;
    float cx = 0.f, cy = 0.f, fx = 1.f, fy = 1.f;
    bool ok = false;
};

ScreenRay MakeScreenRay() {
    ScreenRay r;
    AimCamera(r.cam, r.fwd, r.right, r.up);
    RwV3d s0{}, s1{}, s2{};
    float w, h;
    CVector c = r.cam + r.fwd * 10.f, x = c + r.right, y = c + r.up;
    r.ok = CSprite::CalcScreenCoors(RwV3d{c.x, c.y, c.z}, &s0, &w, &h, false, true) &&
           CSprite::CalcScreenCoors(RwV3d{x.x, x.y, x.z}, &s1, &w, &h, false, true) &&
           CSprite::CalcScreenCoors(RwV3d{y.x, y.y, y.z}, &s2, &w, &h, false, true);
    r.cx = s0.x, r.cy = s0.y;
    r.fx = (s1.x - s0.x) * 10.f, r.fy = (s0.y - s2.y) * 10.f; // screen y grows downward
    r.ok = r.ok && std::fabs(r.fx) > 1.f && std::fabs(r.fy) > 1.f;
    return r;
}

CVector RayThrough(const ScreenRay& r, float px, float py) {
    if (!r.ok) return r.fwd;
    return Normalised(r.fwd + r.right * ((px - r.cx) / r.fx) + r.up * ((r.cy - py) / r.fy), r.fwd);
}

bool PixelOf(const ScreenRay& r, const CVector& world, float& px, float& py) {
    CVector v = world - r.cam;
    float ahead = Dot(v, r.fwd);
    if (!r.ok || ahead < 0.1f) return false;
    px = r.cx + Dot(v, r.right) / ahead * r.fx;
    py = r.cy - Dot(v, r.up) / ahead * r.fy;
    return true;
}

// Where the left stick points, flat and as the camera sees it (up: ahead
// on screen, right: screen right), when it's pushed well over.
bool StickWay(const XINPUT_GAMEPAD& pad, const ScreenRay& r, CVector& way) {
    float lx = pad.sThumbLX / 32767.f, ly = pad.sThumbLY / 32767.f;
    if (std::hypot(lx, ly) < 0.6f) return false;
    CVector fwd = Normalised(CVector(r.fwd.x, r.fwd.y, 0.f), CVector(0.f, 1.f, 0.f));
    CVector right = Normalised(CVector(r.right.x, r.right.y, 0.f), CVector(1.f, 0.f, 0.f));
    way = fwd * ly + right * lx;
    return true;
}

// The ped the left stick points at, as the player sees it: on screen, the
// way the stick points from CJ's own spot on the screen (within maxAngle);
// one behind the camera (no spot on screen) the old way, from CJ across the
// ground. The stick read across the ground missed what's on screen (user
// 2026-10-11: an NPC "in the middle of my right field of view, in between
// CJ and the right ... edge" wasn't picked: stick right meant 90 deg right of
// the camera's line, +-30, but that NPC was ~15-35 deg off it).
CPed* FindTargetByStick(CPlayerPed* cj, const ScreenRay& r, const XINPUT_GAMEPAD& pad, float maxAngle, float range) {
    float lx = pad.sThumbLX / 32767.f, ly = pad.sThumbLY / 32767.f;
    if (std::hypot(lx, ly) < 0.6f) return nullptr;
    float sl = std::hypot(lx, ly);
    lx /= sl, ly /= sl;
    float cx, cy;
    bool cjOnScreen = PixelOf(r, cj->GetPosition() + CVector(0.f, 0.f, 0.5f), cx, cy);
    CVector way;
    StickWay(pad, r, way);
    CVector w = Normalised(CVector(way.x, way.y, 0.f), CVector(0.f, 1.f, 0.f));
    CPed* best = nullptr;
    float bestScore = 1e9f, cosMax = std::cos(maxAngle);
    bool skipDropped = g_aim.droppedRef >= 0 && GetTickCount64() < g_aim.droppedUntil;
    for (int i = 0; i < CPools::ms_pPedPool->m_nSize; i++) {
        CPed* p = CPools::ms_pPedPool->GetAt(i);
        if (!p || p == cj || (skipDropped && CPools::GetPedRef(p) == g_aim.droppedRef)) continue;
        CVector chest = Chest(p);
        float d = (chest - cj->GetPosition()).Magnitude();
        if (d < 0.5f) continue;
        float px, py, c;
        if (cjOnScreen && PixelOf(r, chest, px, py)) { // on screen: the stick's way from CJ there (screen y down)
            float dx = px - cx, dy = cy - py, l = std::hypot(dx, dy);
            if (l < 1.f) continue;
            c = (dx * lx + dy * ly) / l;
        } else { // behind the camera: across the ground from CJ
            CVector to = chest - cj->GetPosition();
            to.z = 0.f;
            if (to.Magnitude() < 0.5f) continue;
            c = Dot(to, w) / to.Magnitude();
        }
        if (c < cosMax || !Targetable(cj, p, r.cam, range)) continue;
        float score = std::acos(std::fmin(c, 1.f)) / maxAngle + d / range; // near and on the line win (as FindTarget)
        if (score < bestScore) bestScore = score, best = p;
    }
    return best;
}

constexpr float kAimEdge = 0.1f; // free aim stays this far in from the screen's edges
constexpr float kCrosshairSpeed = 0.645f; // free aim at full stick, screens a second (~44.5 deg/s; 0.5 = 34.5 measured)
constexpr float kEdgeTurnBoost = 1.5f;    // the camera's turn when the crosshair drags the screen's side, x the crosshair's speed

// Free aim from a world point (a target the stick pulled off, one that's gone).
void FreeAimAt(const ScreenRay& r, const CVector& world) {
    float px, py;
    if (!PixelOf(r, world, px, py)) return;
    g_aim.sx = std::fmin(std::fmax(px / RsGlobal.maximumWidth, kAimEdge), 1.f - kAimEdge);
    g_aim.sy = std::fmin(std::fmax(py / RsGlobal.maximumHeight, kAimEdge), 1.f - kAimEdge);
}

// GTA's crosshair circle at radius `radius` (GetWeaponRadiusOnScreen): its
// half-size in pixels, as CHud::DrawCrossHairs sizes it.
float CrosshairHalf(float radius) {
    return 64.f * radius / 2.f * RsGlobal.maximumWidth / 640.f;
}

// A shot's aim inside the crosshair circle: the recoil spread GTA's circle
// shows (it grows with each shot, GTA's m_fAttackButtonCounter).
CVector Spread(const ScreenRay& r, float px, float py, float radius) {
    static std::mt19937 rng{std::random_device{}()};
    std::uniform_real_distribution<float> unit(0.f, 1.f);
    float d = std::sqrt(unit(rng)) * CrosshairHalf(radius), a = unit(rng) * 2.f * kPi;
    return RayThrough(r, px + std::cos(a) * d, py + std::sin(a) * d);
}

// The MP5 carried on the board as the M4 (user 2026-10-11): GTA's own idle
// with an MP5 (the plain player's) hangs it in one hand at his side, and the
// carry is GTA's pose, so GTA's armed idle (player2armed, the M4's) plays
// over it as a partial loop while he carries it; faded out and gone after.
constexpr int kArmedIdleGroup = 60, kIdleAnim = 3; // ANIM_GROUP_PLAYER2ARMED, ANIM_ID_IDLE

void SetArmedIdleOverlay(CPed* ped, bool on) {
    if (!ped || !ped->m_pRwClump) return;
    CAnimBlendAssociation* a = RpAnimBlendClumpGetFirstAssociation(ped->m_pRwClump);
    for (; a; a = RpAnimBlendGetNextAssociation(a)) {
        if (a->m_nAnimGroup == kArmedIdleGroup && a->m_nAnimId == kIdleAnim && a->m_bPartial) break; // ours (GTA's own isn't partial)
    }
    if (on && !a) {
        a = CAnimManager::AddAnimation(ped->m_pRwClump, kArmedIdleGroup, kIdleAnim);
        if (a) a->m_bPartial = 1, a->m_fBlendAmount = 1.f, a->m_fBlendDelta = 0.f;
    } else if (on && a->m_fBlendDelta < 0.f) {
        a->m_bFreezeLastFrame = 0; // not removed after all (ANIMATION_IS_BLEND_AUTO_REMOVE)
        a->m_fBlendDelta = 8.f;
    } else if (!on && a && a->m_fBlendDelta >= 0.f) {
        a->m_bFreezeLastFrame = 1; // removed once faded out
        a->m_fBlendDelta = -8.f;
    }
}

// Projectiles. GTA's AddProjectile makes them, but for the player it takes
// their way from GTA's camera, or from his facing (gta-reversed
// CWeapon::FireProjectile): on the board, where Skate's camera looked or
// sideways off the board, not at the crosshair (user 2026-10-11: rockets
// "seem to not shoot where you aim them"). The one it just made is found and
// sent where he aims.
void ProjectilesActive(bool* active) {
    for (unsigned i = 0; i < 32; i++) active[i] = gaProjectileInfo[i].m_bActive;
}

CProjectile* NewProjectile(CPed* ped, const bool* before) {
    for (unsigned i = 0; i < 32; i++) {
        if (!before[i] && gaProjectileInfo[i].m_bActive && gaProjectileInfo[i].m_pCreator == ped) return CProjectileInfo::ms_apProjectile[i];
    }
    return nullptr;
}

// A rocket along `dir`, at the speed GTA gave it, turned to face that way
// (an entity's forward is its matrix's y, "up").
void AimRocket(CProjectile* p, const CVector& dir) {
    float speed = p->m_vecMoveSpeed.Magnitude();
    if (speed < 0.05f) speed = 1.f; // GTA's starts it later: 50 m/s
    p->m_vecMoveSpeed = dir * speed;
    CMatrix& m = p->GetMatrix();
    CVector right = Normalised(Cross(dir, CVector(0.f, 0.f, 1.f)), CVector(1.f, 0.f, 0.f));
    m.right = right, m.up = dir, m.at = Cross(right, dir);
    p->UpdateRwMatrix();
    p->UpdateRwFrame();
}

// The grenade group's start-throw and overarm throw (unused: user wants
// underhand only) and its underarm toss (ANIM_ID_GRENADE_WEAPON_THROWU).
constexpr unsigned kStartThrowAnim = 228, kThrowAnim = 230, kTossAnim = 229;

// One of GTA's animations of the weapon's group played over him as a partial
// one from its start, held on its last frame (EndThrowAnims fades it out).
CAnimBlendAssociation* PlayGtaOverlay(CPed* ped, int group, unsigned id) {
    if (!ped || !ped->m_pRwClump || !GtaAnimation(group, static_cast<int>(id))) return nullptr; // its block isn't in memory
    CAnimBlendAssociation* an = RpAnimBlendClumpGetAssociation(ped->m_pRwClump, id);
    if (!an) an = CAnimManager::AddAnimation(ped->m_pRwClump, group, static_cast<int>(id));
    if (!an) return nullptr;
    an->m_bPartial = 1;
    an->m_bPlaying = 1;
    an->m_bLooped = 0;
    an->m_bFreezeLastFrame = 0; // ANIMATION_IS_BLEND_AUTO_REMOVE: not yet
    an->m_bUnlockLastFrame = 0; // ANIMATION_IS_FINISH_AUTO_REMOVE: held on its last frame instead
    an->m_fBlendAmount = 1.f;
    an->m_fBlendDelta = 0.f;
    an->m_fSpeed = 1.f;
    an->m_fCurrentTime = 0.f;
    return an;
}

void FadeOutAnim(CAnimBlendAssociation* an) {
    if (!an) return;
    an->m_bFreezeLastFrame = 1; // removed once faded out
    an->m_fBlendDelta = -8.f;
}

void EndThrowAnims(CPed* ped) {
    if (!ped || !ped->m_pRwClump) return;
    FadeOutAnim(RpAnimBlendClumpGetAssociation(ped->m_pRwClump, kStartThrowAnim));
    FadeOutAnim(RpAnimBlendClumpGetAssociation(ped->m_pRwClump, kThrowAnim));
    FadeOutAnim(RpAnimBlendClumpGetAssociation(ped->m_pRwClump, kTossAnim));
}

// Tests: where the last throw came down, against where it was aimed.
struct ThrowTrack {
    CProjectile* p = nullptr;
    int slot = -1;
    CVector aim, last;
    unsigned from = 0;
    float closest = 1e9f;
} g_throwTrack;

// The thrown thing leaves his hand (GTA's throw arm, as last drawn) for the
// aim point; ammo, satchel's detonator and the sound as GTA's CWeapon::Fire.
void ThrowNow(CPlayerPed* ped, CWeapon& w, CWeaponInfo* wi) {
    eWeaponType type = w.m_eWeaponType;
    // From the hand it's in (skitching goofy: the left, the right is on the car;
    // GTA's throw is mirrored onto that arm: ApplyGtaArms).
    CVector from = g_drawnHand[g_aim.gunHand == 1 ? 1 : 0] + CVector(0.f, 0.f, 0.05f), to = g_aim.point;
    bool before[32];
    ProjectilesActive(before);
    CVector dir = Normalised(to - from, g_aim.dir);
    // GTA's own throw (user 2026-10-11: "Toss distance is insanely far. Take
    // the grenades speed and max throw distance from base game"): made at
    // GTA's full strength (force 1: GTA's AddProjectile gives the weapon's own
    // fastest speed and launch angle, so its longest throw: the molotov 18.5
    // m/s across, 11.1 up, ~20 m), turned across the ground to the aim (GTA
    // sends it the ped's or the camera's way), and slowed, same angle, to come
    // down on a nearer aim point (GTA's own strength formula for a target,
    // (dist - 10)/10, fell 5 m short at 12 m: test 2026-10-11). Past GTA's
    // reach it goes as far as GTA throws. GTA's gravity 0.008 a 1/50 s step;
    // thrown things have no drag (air resistance 1).
    float span = CVector(to.x - from.x, to.y - from.y, 0.f).Magnitude();
    if (!CProjectileInfo::AddProjectile(ped, type, from, 1.f, &dir, nullptr)) {
        Log("Aim: weapon %d's throw failed (GTA made no projectile)", static_cast<int>(type));
        return;
    }
    CProjectile* p = NewProjectile(ped, before);
    CVector gtaSpeed = p ? p->m_vecMoveSpeed : CVector(0.f, 0.f, 0.f);
    float used = 0.f;
    if (p) {
        CVector flat = CVector(to.x, to.y, 0.f) - CVector(p->GetPosition().x, p->GetPosition().y, 0.f);
        float d = flat.Magnitude(), rise = to.z - p->GetPosition().z;
        float across = CVector(gtaSpeed.x, gtaSpeed.y, 0.f).Magnitude(), most = gtaSpeed.Magnitude();
        float angle = std::atan2(gtaSpeed.z, std::fmax(across, 1e-4f)), c = std::cos(angle);
        // The speed (per step) that carries it d across and `rise` up at GTA's angle.
        float under = 2.f * c * c * (d * std::tan(angle) - rise);
        used = under > 1e-4f ? std::fmin(std::sqrt(0.008f * d * d / under), most) : most;
        if (d > 1e-3f) p->m_vecMoveSpeed = (Normalised(flat, flat) * c + CVector(0.f, 0.f, std::sin(angle))) * used;
    }
    if (type == WEAPONTYPE_SATCHEL_CHARGE) { // GTA hands him the detonator
        ped->GiveWeapon(WEAPONTYPE_DETONATOR, 1, true);
        if (w.m_nAmmoTotal <= 1) ped->SetCurrentWeapon(WEAPONTYPE_DETONATOR);
    }
    ped->m_weaponAudio.WeaponFire(type, ped, 145); // AE_WEAPON_FIRE
    {   // for replays: the throw's sound (the flight isn't recorded yet)
        ReplayShot s;
        s.kind = kShotGun, s.weapon = static_cast<int16_t>(type), s.a = from, s.smoke = false;
        ReplayAddShot(s);
    }
    if (w.m_nAmmoInClip) w.m_nAmmoInClip--;
    if (w.m_nAmmoTotal) w.m_nAmmoTotal--;
    w.m_nState = WEAPONSTATE_FIRING;
    unsigned now = CTimer::m_snTimeInMilliseconds;
    w.m_nTimeForNextShot = now;
    if (!w.m_nAmmoInClip && w.m_nAmmoTotal) w.m_nState = WEAPONSTATE_RELOADING, w.m_nTimeForNextShot = now + 400;
    g_aim.shots++;
    Log("Aim: threw weapon %d at %.1f %.1f %.1f (%.1f m off; GTA's full throw %.1f m/s across, %.1f up; thrown at %.1f m/s%s; %u left)", static_cast<int>(type), to.x,
        to.y, to.z, span, CVector(gtaSpeed.x, gtaSpeed.y, 0.f).Magnitude() * 50.f, gtaSpeed.z * 50.f, used * 50.f, p ? "" : ", PROJECTILE NOT FOUND", w.m_nAmmoTotal);
    if (g_test.enabled && p) {
        g_throwTrack = ThrowTrack{};
        g_throwTrack.p = p, g_throwTrack.aim = to, g_throwTrack.from = now, g_throwTrack.last = p->GetPosition();
        for (int i = 0; i < 32; i++) if (CProjectileInfo::ms_apProjectile[i] == p) g_throwTrack.slot = i;
        Log("Test: throw start speed %.2f %.2f %.2f m/s, air resistance %.4f", p->m_vecMoveSpeed.x * 50.f, p->m_vecMoveSpeed.y * 50.f,
            p->m_vecMoveSpeed.z * 50.f, p->m_fAirResistance);
    }
}

// Tests: follows the last throw until it's gone (exploded) or 6 s.
void TrackThrow() {
    ThrowTrack& t = g_throwTrack;
    if (!t.p) return;
    bool alive = t.slot >= 0 && gaProjectileInfo[t.slot].m_bActive && CProjectileInfo::ms_apProjectile[t.slot] == t.p;
    unsigned age = CTimer::m_snTimeInMilliseconds - t.from;
    if (alive) {
        t.last = t.p->GetPosition();
        t.closest = std::fmin(t.closest, (t.last - t.aim).Magnitude());
    }
    if (!alive || age > 6000) {
        Log("Test: the throw %s after %.2f s at %.1f %.1f %.1f, %.2f m from the aim point (closest %.2f m)", alive ? "still lies" : "is gone",
            age / 1000.f, t.last.x, t.last.y, t.last.z, (t.last - t.aim).Magnitude(), t.closest);
        t.p = nullptr;
    }
}

// RB aims as with a gun; LB tosses UNDERHAND, GTA's own underarm throw (anim
// 229, "throwu"; user 2026-10-11: "No overhand tossing ... only underhand
// charges, like in the base game"; its start-throw wind-up and overarm
// throw, 228/230, raise it by his head: photos 2026-10-11). Held, the arm
// stays drawn back (the animation held near its start) until LB is let go;
// tapped, it swings straight through. The thing leaves his hand at GTA's
// release moment for this animation (the weapon info's loop fire time,
// 0.2 s: low in front of his hips) and flies to the aim point. A toss under
// way finishes even if RB is let go.
// s into the underarm toss where a held LB keeps the arm drawn back: low
// beside him, just before GTA's release at 0.2 (photos 2026-10-11: at 0.08
// the hand was up by his head, overhand-looking)
constexpr float kTossHold = 0.17f;
void UpdateThrow(CPlayerPed* ped, CWeapon& w, bool aiming, bool lbHeld, bool lbPressed, bool onBoard, float dt) {
    Aim& a = g_aim;
    int type = static_cast<int>(w.m_eWeaponType);
    CWeaponInfo* wi = CWeaponInfo::GetWeaponInfo(w.m_eWeaponType, ped->GetWeaponSkill(w.m_eWeaponType));
    bool can = onBoard && wi && Throwable(type) && type == a.weapon && (w.m_nAmmoTotal || w.m_nAmmoInClip);
    if (!can && a.throwPhase) EndThrowAnims(ped), a.throwPhase = 0;
    if (can) {
        int group = static_cast<int>(wi->m_nAnimToPlay);
        unsigned now = CTimer::m_snTimeInMilliseconds;
        if (a.nextShot > now + 5000) a.nextShot = now; // a loaded save sets the clock back
        if (a.throwPhase == 0 && aiming && lbPressed && now >= a.nextShot && w.m_nState != WEAPONSTATE_RELOADING) {
            if (PlayGtaOverlay(ped, group, kTossAnim)) {
                a.throwPhase = 1, a.throwLetGo = false, a.thrown = false;
            } else { // GTA's throw animations aren't in memory: thrown at once, no arm swing
                Log("Aim: weapon %d: GTA's throw animations (group %d) aren't loaded", type, group);
                ThrowNow(ped, w, wi);
                a.nextShot = now + 500;
            }
        }
        if (a.throwPhase > 0 && !lbHeld) a.throwLetGo = true;
        if (a.throwPhase > 0) {
            CAnimBlendAssociation* an = RpAnimBlendClumpGetAssociation(ped->m_pRwClump, kTossAnim);
            float total = an && an->m_pHierarchy ? an->m_pHierarchy->m_fTotalTime : 0.f;
            if (an && a.throwPhase == 1) {
                if (!a.throwLetGo && an->m_fCurrentTime >= kTossHold) {
                    // Held: the arm stays drawn back (crawling, not stopped:
                    // GTA doesn't pose him from a stopped animation).
                    an->m_fCurrentTime = kTossHold;
                    an->m_fSpeed = 0.001f;
                } else if (a.throwLetGo) {
                    an->m_fSpeed = 1.f;
                    a.throwPhase = 2;
                }
            }
            float release = *reinterpret_cast<const float*>(&wi->m_nAnimLoopFire); // GTA's for the underarm toss (a float in seconds)
            if (!(release > kTossHold && release < total)) release = total * 0.3f;
            if (a.throwPhase == 2 && !a.thrown && (!an || an->m_fCurrentTime >= release)) a.thrown = true, ThrowNow(ped, w, wi);
            if (!an || (a.throwPhase == 2 && an->m_fCurrentTime >= total - 0.01f)) {
                if (!a.thrown) a.thrown = true, ThrowNow(ped, w, wi);
                FadeOutAnim(an);
                a.throwPhase = 0;
                a.nextShot = now + 300;
            }
        }
    }
    a.throwW = std::fmin(1.f, std::fmax(0.f, a.throwW + (a.throwPhase ? dt / 0.1f : -dt / 0.15f)));
    if (g_test.enabled) TrackThrow();
}

// The minigun's hold: GTA's own (its weapon group's fire animation, 224,
// FLAME_FIRE for the "flame" group) played over him as a partial one, held at
// the weapon info's loop start (crawling: GTA doesn't pose him from a stopped
// animation); faded out and gone when he puts it away or leaves the board.
void SetMinigunOverlay(CPlayerPed* ped, bool on) {
    if (!ped || !ped->m_pRwClump) return;
    CWeaponInfo* wi = CWeaponInfo::GetWeaponInfo(WEAPONTYPE_MINIGUN, ped->GetWeaponSkill(WEAPONTYPE_MINIGUN));
    int group = wi ? static_cast<int>(wi->m_nAnimToPlay) : 29; // ANIM_GROUP_FLAME
    CAnimBlendAssociation* a = RpAnimBlendClumpGetFirstAssociation(ped->m_pRwClump);
    for (; a; a = RpAnimBlendGetNextAssociation(a)) {
        if (a->m_nAnimGroup == group && a->m_nAnimId == 224 && a->m_bPartial) break; // ours
    }
    float hold = wi ? wi->m_fAnimLoopStart : 0.37f;
    if (on && !a) {
        a = PlayGtaOverlay(ped, group, 224);
        static bool logged = false;
        if (!a && !logged) Log("Aim: GTA's minigun animations (group %d) aren't loaded: held without them", group), logged = true;
    }
    if (on && a) {
        a->m_bFreezeLastFrame = 0, a->m_fBlendDelta = 0.f, a->m_fBlendAmount = 1.f;
        a->m_fCurrentTime = hold, a->m_fSpeed = 0.001f;
    } else if (!on && a && a->m_fBlendDelta >= 0.f) {
        FadeOutAnim(a);
    }
    g_aim.minigunPose = on && a;
}

// LB while aiming: one shot when the gun is ready, paced like GTA's drive-bys
// (the on-foot pace comes from the shooting animation, which he isn't playing).
void Shoot(CPlayerPed* ped, CWeapon& w, CPed* target, const ScreenRay& r) {
    Aim& a = g_aim;
    unsigned now = CTimer::m_snTimeInMilliseconds;
    // The game's clock goes back when a save is loaded: a next-shot time
    // from before stopped every gun for good (user 2026-10-11: no shots after
    // loading a save, not even after restarting the engine).
    if (a.nextShot > now + 5000) a.nextShot = now;
    const char* why = now < a.nextShot ? nullptr : w.m_nState == WEAPONSTATE_RELOADING ? "reloading"
                      : (w.m_nState != WEAPONSTATE_READY && w.m_nState != WEAPONSTATE_FIRING) ? "the weapon isn't ready"
                      : (w.m_nAmmoInClip == 0 && w.m_nAmmoTotal == 0) ? "out of ammo" : "";
    // Fire held with no shot for 3 s: why, once (the reports are ours to read).
    if (why && *why) {
        if (!a.blockedSince) a.blockedSince = now;
        else if (now - a.blockedSince > 3000 && !a.blockedLogged) {
            Log("Aim: fire held 3 s with weapon %d and no shot: %s (state %d, clip %u, ammo %u, next shot %+d ms)", static_cast<int>(w.m_eWeaponType), why,
                static_cast<int>(w.m_nState), w.m_nAmmoInClip, w.m_nAmmoTotal, static_cast<int>(w.m_nTimeForNextShot - now));
            a.blockedLogged = true;
        }
    }
    if (!why || *why) return;
    a.blockedSince = 0, a.blockedLogged = false;
    CWeaponInfo* wi = CWeaponInfo::GetWeaponInfo(w.m_eWeaponType, ped->GetWeaponSkill(w.m_eWeaponType));
    if (!wi) return;
    // From the barrel's tip as last drawn, moved on by a frame of the board's
    // motion (the pose drawn is a frame old; riding fast it trailed the gun).
    const float* bv = g_skate.pose.velocity;
    float frame = CTimer::ms_fTimeStep / 50.f;
    CVector origin = a.haveMuzzle ? a.muzzle + CVector(bv[0], bv[1], bv[2]) * frame
                                  : (a.haveHand ? a.hand : ped->GetPosition() + CVector(0.f, 0.f, 0.5f)) + a.dir * 0.3f;
    // Where the spread circle is centred: the target, or the free crosshair.
    float px = a.sx * RsGlobal.maximumWidth, py = a.sy * RsGlobal.maximumHeight;
    // A locked target behind the camera (riding sideways, a target to his
    // side and back) has no pixel: its shots went where the free crosshair
    // was (test 2026-10-11: a rocket at a target 62 deg round on his left
    // flew straight ahead). Then each shot is aimed from the gun at the
    // target, spread by the same angle as the circle.
    bool onScreen = !target || PixelOf(r, a.point, px, py);
    auto shotAt = [&](const CVector& from, float radius) {
        if (onScreen) return r.cam + Spread(r, px, py, radius) * (a.point - r.cam).Magnitude(); // somewhere inside GTA's crosshair circle
        static std::mt19937 rng{std::random_device{}()};
        std::uniform_real_distribution<float> unit(0.f, 1.f);
        CVector to = a.point - from, way = Normalised(to, a.dir);
        CVector side = Normalised(Cross(way, CVector(0.f, 0.f, 1.f)), CVector(1.f, 0.f, 0.f)), up = Cross(side, way);
        float cone = std::atan(CrosshairHalf(radius) / std::fmax(r.fx, 1.f)), d = std::sqrt(unit(rng)) * cone, t = unit(rng) * 2.f * kPi;
        return from + (way + side * (std::tan(d) * std::cos(t)) + up * (std::tan(d) * std::sin(t))) * to.Magnitude();
    };
    // GTA's circle; locked on, half of it (GTA's lock-on mostly hits; the
    // circle's growth with each shot still widens it).
    float radius = ped->GetWeaponRadiusOnScreen() * (target ? 0.5f : 1.f);
    eWeaponType type = w.m_eWeaponType;
    bool fired = false;
    if (wi->m_nWeaponFire == WEAPON_FIRE_INSTANT_HIT) {
        // The hit is made here, through GTA's own bullet impact: GTA's
        // FireInstantHit takes the player's aim from its own aiming camera,
        // which a skater doesn't use (2026-10-10 tests: no hits from it,
        // hits this way). Shotguns fire pellets, as GTA's do.
        int pellets = type == WEAPONTYPE_SHOTGUN || type == WEAPONTYPE_SAWNOFF ? 15 : type == WEAPONTYPE_SPAS12 ? 4 : 1;
        float range = std::fmax(wi->m_fWeaponRange, 10.f);
        // Akimbo: the two guns take turns, right, left, right..., at twice the
        // pace, as GTA's own dual wield (fired in the same frame, the off
        // hand's shot, sound and smoke hid in the first's: user 2026-10-11 "I
        // clearly see only one pistol shooting"). A gun whose arm can't point at
        // the target sits its turn out. Each takes a round (GTA's twin clip is
        // two guns' worth: the sawn-off's 4 are 2 each).
        CVector origins[2] = {origin, origin};
        bool leftHand[2] = {a.gunHand == 1, true};
        int guns = 1;
        if (a.twin) {
            bool canL = a.handCanFire[1] && a.haveMuzzle2, canR = a.handCanFire[0];
            bool useLeft = canL && (a.twinLeftNext || !canR);
            if (useLeft) origins[0] = a.muzzle2 + CVector(bv[0], bv[1], bv[2]) * frame;
            leftHand[0] = useLeft;
            a.twinLeftNext = !useLeft;
            a.twinBoth = canL && canR;
        }
        int hits = 0;
        TraceSlot tracesBefore[16]; // the tracers this shot adds, for replays
        std::copy(GtaTraces(), GtaTraces() + 16, tracesBefore);
        for (int g = 0; g < guns; g++) {
            if (g > 0 && !w.m_nAmmoInClip) break; // the clip ran out on the first gun
            const CVector& from = origins[g];
            for (int i = 0; i < pellets; i++) {
                CVector at = shotAt(from, radius); // inside GTA's crosshair circle (or its angle round an off-screen target)
                CVector end = from + Normalised(at - from, a.dir) * range;
                CColPoint hit{};
                CEntity* victim = nullptr;
                CVector start = from;
                CWorld::pIgnoreEntity = ped;
                // As GTA's own player shot: riders on bikes, tyres and the dead
                // count, and a hit on a car through its glass (or a bike's rider)
                // goes to the person inside (user 2026-10-13: drivers couldn't be
                // shot through the windshield; the line stopped at the car).
                CWorld::bIncludeDeadPeds = true, CWorld::bIncludeCarTyres = true, CWorld::bIncludeBikers = true;
                bool any = CWorld::ProcessLineOfSight(start, end, hit, victim, true, true, true, true, true, false, false, true);
                CEntity* lineHit = victim;
                if (any && victim && victim->m_nType == ENTITY_TYPE_VEHICLE && !CWeapon::CheckForShootingVehicleOccupant(&victim, &hit, type, start, end) &&
                    victim == lineHit)
                    ShotIntoOccupant(static_cast<CVehicle*>(lineHit), start, end, hit, victim); // GTA's never swapped (see ShotIntoOccupant)
                if (g_test.enabled && i == 0 && any) {
                    static const char* const kKinds[] = {"nothing", "a building", "a vehicle", "a ped", "an object", "a dummy"};
                    int kind = victim ? std::min<int>(victim->m_nType, 5) : 0;
                    Log("Aim:   the shot hit %s%s", kKinds[kind], victim != lineHit ? " (inside the vehicle the line hit: GTA's occupant check)" : "");
                }
                CWorld::bIncludeDeadPeds = false, CWorld::bIncludeCarTyres = false, CWorld::bIncludeBikers = false;
                CWorld::pIgnoreEntity = nullptr;
                if (any) {
                    w.DoBulletImpact(ped, victim, &start, &end, &hit, 0);
                    if (victim && victim->m_nType == ENTITY_TYPE_PED) hits++;
                    // For replays: the impact's effects as GTA's DoBulletImpact makes
                    // them (sparks/dust or blood, and the hit's sound).
                    ReplayShot s;
                    s.kind = kShotImpact, s.weapon = static_cast<int16_t>(type);
                    s.a = hit.m_vecPoint, s.b = hit.m_vecNormal, s.surface = hit.m_nSurfaceTypeB;
                    s.blood = victim && victim->m_nType == ENTITY_TYPE_PED;
                    s.amount = s.blood ? (hit.m_nPieceTypeB == 9 ? 16 : 8) : 8; // 9: PED_PIECE_HEAD
                    float dn = Dot(Normalised(end - from, a.dir), hit.m_vecNormal);
                    s.angle = dn < 0.f ? std::asin(std::fmin(1.f, -dn)) * 180.f / kPi : -1.f;
                    const float dnBalance = *reinterpret_cast<float*>(0x8D12C0); // CCustomBuildingDNPipeline::m_fDNBalanceParam
                    float day = hit.m_nLightingA.day * 0.5f / 15.f, night = hit.m_nLightingA.night * 0.5f / 15.f;
                    s.light = day + (night - day) * dnBalance; // tColLighting::GetCurrentLighting
                    ReplayAddShot(s);
                }
                CVector stop = any ? hit.m_vecPoint : end;
                if (i == 0 || i % 3 == 0) CBulletTraces::AddTrace(&start, &stop, type, ped);
            }
            CVector dir = a.dir, smokeAt = from;
            g_fx.TriggerGunshot(ped, smokeAt, dir, true); // GTA's muzzle smoke and flash
            ped->DoGunFlash(4, leftHand[g]);
            ped->m_weaponAudio.WeaponFire(type, ped, 145); // AE_WEAPON_FIRE
            ReplayShot s; // for replays: the smoke and the sound (the flash is in each tick's gun)
            s.kind = kShotGun, s.weapon = static_cast<int16_t>(type), s.a = smokeAt, s.b = dir;
            ReplayAddShot(s);
            // Ammo as GTA's own FireFromCar takes it.
            if (w.m_nAmmoInClip) w.m_nAmmoInClip--;
            if (w.m_nAmmoTotal) w.m_nAmmoTotal--;
        }
        for (int k = 0; k < 16; k++) { // the tracers it added (GTA picks a 2-5 m piece of each line at random)
            const TraceSlot& t = GtaTraces()[k];
            const TraceSlot& was = tracesBefore[k];
            if (!t.exists || (was.exists && was.created == t.created && (was.start - t.start).Magnitude() < 0.001f)) continue;
            ReplayShot s;
            s.kind = kShotTrace, s.weapon = static_cast<int16_t>(type), s.a = t.start, s.b = t.end;
            s.radius = t.radius, s.life = t.life, s.alpha = t.alpha;
            ReplayAddShot(s);
        }
        reinterpret_cast<void(__cdecl*)(int, CEntity*, CPed*)>(0x532010)(CRIME_FIRE_WEAPON, nullptr, ped); // CCrime::ReportCrime
        w.m_nState = WEAPONSTATE_FIRING;
        w.m_nTimeForNextShot = now;
        if (!w.m_nAmmoInClip && w.m_nAmmoTotal) {
            w.m_nState = WEAPONSTATE_RELOADING;
            w.m_nTimeForNextShot = now + (wi->m_nFlags.bReload ? (wi->m_nFlags.bTwinPistol ? 2000u : 1000u) : wi->m_nFlags.bLongReload ? 1000u : 400u);
        }
        fired = true;
        if (g_test.enabled) {
            Log("Aim: shot hit %d of %d pellets on peds, from the %s gun at %.2f %.2f %.2f%s", hits, pellets, leftHand[0] ? "left" : "right", origins[0].x, origins[0].y,
                origins[0].z, a.twin ? " (akimbo)" : "");
        }
    } else if (type == WEAPONTYPE_RLAUNCHER || type == WEAPONTYPE_RLAUNCHER_HS) {
        // GTA fires the player's rocket launcher only from its own aiming
        // camera, and AddProjectile sends a player's rocket GTA's camera's way:
        // the new rocket is turned to the aim (AimRocket). A heat seeker locked
        // on homes in on the target (GTA's own homing rocket).
        CVector d = Normalised(shotAt(origin, radius) - origin, a.dir);
        bool before[32];
        ProjectilesActive(before);
        eWeaponType rocket = type == WEAPONTYPE_RLAUNCHER_HS && target ? WEAPONTYPE_ROCKET_HS : WEAPONTYPE_ROCKET;
        fired = CProjectileInfo::AddProjectile(ped, rocket, origin, 0.f, &d, target);
        if (fired) {
            CProjectile* p = NewProjectile(ped, before);
            if (p) AimRocket(p, d);
            if (g_test.enabled) {
                Log("Aim: rocket %s along %.2f %.2f %.2f%s", p ? "sent" : "NOT FOUND", d.x, d.y, d.z, rocket == WEAPONTYPE_ROCKET_HS ? " (heat seeking the locked target)" : "");
            }
            ped->m_weaponAudio.WeaponFire(type, ped, 145);
            ReplayShot s; // for replays: its sound (the rocket's flight isn't recorded yet)
            s.kind = kShotGun, s.weapon = static_cast<int16_t>(type), s.a = origin, s.b = d, s.smoke = false;
            ReplayAddShot(s);
            if (w.m_nAmmoInClip) w.m_nAmmoInClip--;
            if (w.m_nAmmoTotal) w.m_nAmmoTotal--;
            w.m_nState = w.m_nAmmoTotal ? WEAPONSTATE_RELOADING : WEAPONSTATE_FIRING;
            w.m_nTimeForNextShot = now + 1000;
        }
    } else { // the flamethrower and the rest: GTA's own Fire aims at a given point
        CVector at = a.point;
        fired = w.Fire(ped, &origin, &origin, target, &at, nullptr);
    }
    float pace = (wi->m_fAnimLoopEnd - wi->m_fAnimLoopStart) * 900.f * (a.twin && a.twinBoth ? 0.5f : 1.f); // akimbo: two guns taking turns (one alone keeps its own pace)
    a.nextShot = now + static_cast<unsigned>(std::fmax(pace, 80.f));
    if (!fired) return;
    a.shots++;
    a.lastShotAt = GetTickCount64();
    if (RecoilAnimated(static_cast<int>(type))) { // GTA's fire animation's kick from its fire moment (AimBody)
        a.recoilGroup = static_cast<int>(wi->m_nAnimToPlay);
        a.recoilFrom = now ? now : 1;
        a.recoilStart = wi->m_fAnimLoopStart;
        a.recoilFire = *reinterpret_cast<const float*>(&wi->m_nAnimLoopFire); // a float in seconds (plugin-sdk types it unsigned)
        a.recoilEnd = wi->m_fAnimLoopEnd;
    }
    if (ped->m_pPlayerData) ped->m_pPlayerData->m_fAttackButtonCounter += 1.f; // GTA's crosshair (and spread) grows with each shot
    if (g_test.enabled) {
        Log("Aim: shot %d with weapon %d%s (clip %u, ammo %u, crosshair %.2f)", a.shots, static_cast<int>(type), target ? " at the locked target" : "",
            w.m_nAmmoInClip, w.m_nAmmoTotal, radius);
    }
}

void ResetAim() {
    Aim& a = g_aim;
    if (a.active || a.targetRef >= 0) CWeaponEffects::ClearCrossHair(0);
    a.active = false;
    if (a.reloadTotal) EndReloadAnim(FindPlayerPed(-1)); // off the board mid-reload: not left on his arms
    SetArmedIdleOverlay(FindPlayerPed(-1), false);
    SetMinigunOverlay(FindPlayerPed(-1), false);
    a.zoom = a.arm = a.carry = a.swap = a.grip = a.reload = 0.f;
    a.camTurn = 0.f;
    if (a.throwPhase) EndThrowAnims(FindPlayerPed(-1)); // off the board mid-throw
    a.throwPhase = 0, a.throwW = 0.f;
    a.reloadTotal = 0;
    a.nextShot = 0, a.blockedSince = 0, a.blockedLogged = false; // game ms: a loaded save sets the clock back
    a.recoilFrom = 0;
    a.weapon = a.gunHand = 0;
    a.haveChest = false;
    RestoreGunDrawing();
    CWorld::Players[0].m_PlayerData.m_fAttackButtonCounter = 0.f; // our shots' crosshair growth stays on the board
    a.targetRef = -1;
    a.havePoint = a.haveHand = false;
    if (g_session) g_api.set_input_filter(g_session, 0);
}

// Each skating frame, before the engine steps (the filter applies to it).
void UpdateAim(CPlayerPed* ped, float dt) {
    Aim& a = g_aim;
    a.test = g_test.enabled;
    char env[32]; // test photos: which hand axes the gun lies along (see AimBody)
    if (g_test.enabled && GetEnvironmentVariableA("SK_GUN_AXIS", env, sizeof env)) g_gunAxis = std::abs(std::atoi(env)) % 6;
    if (g_test.enabled && GetEnvironmentVariableA("SK_GUN_UP", env, sizeof env)) g_gunUp = std::abs(std::atoi(env)) % 6;
    if (g_test.enabled && GetEnvironmentVariableA("SK_STOCK_CUT", env, sizeof env)) g_stockCut = static_cast<float>(std::atof(env));
    a.traceArms = g_test.enabled && GetEnvironmentVariableA("SK_ARM_TRACE", env, sizeof env) && env[0] == '1';
    XINPUT_GAMEPAD p{};
    bool havePad = ReadAimPad(p);
    WORD buttons = havePad ? p.wButtons : 0, pressed = buttons & ~a.buttons;
    a.buttons = buttons;
    bool lb = (buttons & XINPUT_GAMEPAD_LEFT_SHOULDER) != 0;
    if (!lb && !g_drop.open && !g_kit.gesturePressed && (pressed & (XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT))) {
        CycleWeapon(ped, (pressed & XINPUT_GAMEPAD_DPAD_RIGHT) ? 1 : -1);
    }
    SkFeedback f{};
    bool onBoard = g_api.feedback(g_session, &f) == 0 && OnBoardState(f.state);
    CWeapon& w = ped->m_aWeapons[ped->m_nSelectedWepSlot];
    bool gun = IsGun(ped, w);
    bool aiming = onBoard && !g_drop.open && (buttons & XINPUT_GAMEPAD_RIGHT_SHOULDER) && gun && !(g_skitch.holding && (TwoHanded(static_cast<int>(w.m_eWeaponType)) || w.m_eWeaponType == WEAPONTYPE_MINIGUN)); // skitching: one hand is on the car
    // A two-handed gun rides in both hands while he's on the board (not
    // bailing: the ragdoll's arms go free); switching guns eases it.
    if (gun && static_cast<int>(w.m_eWeaponType) != a.weapon) {
        // One long gun for another: the hold carries on (on the same
        // shoulder); otherwise a new gun comes out in the right hand (test
        // 2026-10-11: AR -> SPAS restarted the carry and snapped both arms).
        bool longToLong = TwoHanded(a.weapon) && TwoHanded(static_cast<int>(w.m_eWeaponType));
        a.weapon = static_cast<int>(w.m_eWeaponType);
        if (!longToLong) a.carry = 0.f, a.gunHand = 0;
        if (g_skitch.holding) a.gunHand = g_skitch.leftArm ? 0 : 1; // skitching: it comes out in the hand that's free
        a.swap = 0.f;
    }
    if (!gun) a.weapon = a.carry > 0.f ? a.weapon : 0;
    bool carrying = gun && onBoard && TwoHanded(a.weapon);
    a.carry = std::fmin(1.f, std::fmax(0.f, a.carry + (carrying ? dt / 0.3f : -dt / 0.25f)));
    SetArmedIdleOverlay(ped, carrying && a.weapon == WEAPONTYPE_MP5 && a.reload <= 0.f); // not over GTA's reload (two partial ones share)
    SetMinigunOverlay(ped, gun && onBoard && a.weapon == WEAPONTYPE_MINIGUN);
    a.grip = std::fmin(1.f, std::fmax(0.f, a.grip + (gun && onBoard ? dt / 0.2f : -dt / 0.2f)));
    {   // Akimbo: GTA's own test (the weapon info at his skill gives him two).
        CWeaponInfo* twi = gun ? CWeaponInfo::GetWeaponInfo(w.m_eWeaponType, ped->GetWeaponSkill(w.m_eWeaponType)) : nullptr;
        bool twin = twi && twi->m_nFlags.bTwinPistol && Gangster(static_cast<int>(w.m_eWeaponType));
        if (g_skitch.holding) twin = false; // skitching: one hand is on the car, one gun in the other (before the log: it said so every frame)
        if (twin != a.twin && gun) Log("Aim: weapon %d %s", static_cast<int>(w.m_eWeaponType), twin ? "dual-wielded (akimbo: a gun in each hand)" : "single");
        a.twin = twin;
        if (twin) a.gunHand = 0, a.swap = 0.f; // a gun in each hand: nothing to hand over
    }
    // Skitching: the gun (or grenade) goes to the free hand, handed over if
    // it's in the one reaching for the car (UpdateSkitch waits for it).
    if (g_skitch.holding && gun && !CrossBody(a.weapon) && a.swap <= 0.f && a.reload <= 0.f && !a.throwPhase) {
        int free = g_skitch.leftArm ? 0 : 1;
        if (a.gunHand != free) {
            a.swap = 0.001f;
            a.swapTo = free;
            Log("Aim: weapon %d to the %s hand (the other one holds the car)", a.weapon, free ? "left" : "right");
        }
    }
    if (g_test.enabled) { // test photos: finger curls, "base,tip" degrees
        auto curl = [&](const char* name, float* out) {
            float b, t;
            if (GetEnvironmentVariableA(name, env, sizeof env) && sscanf_s(env, "%f,%f", &b, &t) == 2) out[0] = b * kPi / 180.f, out[1] = t * kPi / 180.f;
        };
        curl("SK_CURL_GRIP", g_curlGrip);
        curl("SK_CURL_FORE", g_curlFore);
        if (GetEnvironmentVariableA("SK_AIM_HELPER", env, sizeof env)) g_helperTurn = static_cast<float>(std::atof(env));
        if (GetEnvironmentVariableA("SK_AIM_SPLIT", env, sizeof env)) g_chestSplit = static_cast<float>(std::atof(env));
        g_recoilConj = GetEnvironmentVariableA("SK_RECOIL_CONJ", env, sizeof env) && env[0] == '1';
        // SK_TEST_CLOCKJUMP 1: the next-shot time far ahead, as after loading
        // a save (the game clock goes back); SK_TEST_CLIP N: the clip cut to N
        // (a reload at a known moment). Each once per setting.
        static bool jumped = false, clipped = false;
        if (GetEnvironmentVariableA("SK_TEST_CLOCKJUMP", env, sizeof env) && env[0] == '1') {
            if (!jumped) a.nextShot = CTimer::m_snTimeInMilliseconds + 600000, jumped = true, Log("Test: next shot set 600 s ahead (a clock jump)");
        } else {
            jumped = false;
        }
        if (GetEnvironmentVariableA("SK_TEST_CLIP", env, sizeof env) && env[0] >= '1' && env[0] <= '9') {
            if (!clipped && gun && w.m_nAmmoInClip > static_cast<unsigned>(std::atoi(env))) w.m_nAmmoInClip = static_cast<unsigned>(std::atoi(env)), clipped = true;
        } else {
            clipped = false;
        }
        g_jitterTrace = GetEnvironmentVariableA("SK_JITTER_TRACE", env, sizeof env) && env[0] == '1';
    }
    ScreenRay r = MakeScreenRay();
    const CVector& cam = r.cam;
    float range = AimRange(ped, w);
    // GTA's crosshair (and spread) settles back between shots, as its
    // shooting task does (pow(0.96, time step)); he isn't running that task.
    if (ped->m_pPlayerData) ped->m_pPlayerData->m_fAttackButtonCounter *= std::pow(0.96f, CTimer::ms_fTimeStep);
    if (aiming && !a.active) {
        // Where GTA's third-person crosshair sits (0.53, 0.4) is on CJ's
        // shoulder from Skate's lower camera: it starts where GTA's points
        // instead, straight ahead past him, at chest height 25 m out.
        a.sx = CCamera::m_f3rdPersonCHairMultX;
        a.sy = CCamera::m_f3rdPersonCHairMultY;
        CVector level = Normalised(CVector(r.fwd.x, r.fwd.y, 0.f), r.fwd);
        FreeAimAt(r, ped->GetPosition() + CVector(0.f, 0.f, 1.6f) + level * 25.f); // above his head from the camera
        a.droppedRef = -1;
        if (ped->m_pPlayerData) ped->m_pPlayerData->m_fAttackButtonCounter = 0.f; // as GTA starts aiming
        CVector d = RayThrough(r, a.sx * RsGlobal.maximumWidth, a.sy * RsGlobal.maximumHeight);
        CPed* t = nullptr;
        CVector way;
        t = FindTargetByStick(ped, r, p, 35.f * kPi / 180.f, range); // the left stick points at one
        if (t && !Lockable(Chest(t))) t = nullptr;
        char side[32]; // the script's env writes "1.000000"
        if (g_test.enabled && a.haveChest && GetEnvironmentVariableA("SK_LOCK_SIDE", side, sizeof side)) {
            // Tests: the reachable ped nearest his chest's front on his left
            // or right (the camera-relative stick picked the same ped for
            // both sides from the standing camera: test 2026-10-11).
            float want = static_cast<float>(std::atof(side)), best = 1e9f; // 1 left, -1 right, 0 off
            for (int i = 0; want != 0.f && i < CPools::ms_pPedPool->m_nSize; i++) {
                CPed* q = CPools::ms_pPedPool->GetAt(i);
                if (!q || q == ped) continue;
                float yaw = ChestYaw(Chest(q));
                Log("Aim: test lock side %.0f: ped at %.1f %.1f, %.0f deg, %s", want, Chest(q).x, Chest(q).y, yaw * 180.f / kPi,
                    Targetable(ped, q, cam, range) ? "targetable" : "not targetable");
                if (!Targetable(ped, q, cam, range)) continue;
                float score = std::fabs(want) > 1.5f ? -std::fabs(yaw) : std::fabs(yaw); // +-2: the one furthest round that side
                if (yaw * want > 0.f && (Lockable(Chest(q)) || g_aim.twin) && score < best) best = score, t = q;
            }
        }
        if (!t) t = FindTarget(ped, cam, d, 20.f * kPi / 180.f, range); // a close target in view: locked on
        if (t && !Lockable(Chest(t))) t = nullptr;                   // ...that the gun can reach round to
        a.targetRef = t ? CPools::GetPedRef(t) : -1;
        a.beyondSince = 0;
        Log("Aim: on with weapon %d (%s)", static_cast<int>(w.m_eWeaponType), t ? "locked on" : "free aim");
        if (!t) { // why nobody near was locked (user 2026-10-11: lock-on "works worse"): the 3 nearest live peds
            CPed* near3[3] = {};
            float nd[3] = {1e9f, 1e9f, 1e9f};
            for (int i = 0; i < CPools::ms_pPedPool->m_nSize; i++) {
                CPed* q = CPools::ms_pPedPool->GetAt(i);
                if (!q || q == ped || !q->IsAlive() || (q->bInVehicle && !g_test.enabled)) continue; // (tests: people in vehicles listed too)
                float dq = (Chest(q) - ped->GetPosition()).Magnitude();
                for (int k = 0; k < 3; k++) {
                    if (dq < nd[k]) {
                        for (int j = 2; j > k; j--) nd[j] = nd[j - 1], near3[j] = near3[j - 1];
                        nd[k] = dq, near3[k] = q;
                        break;
                    }
                }
            }
            float lx = p.sThumbLX / 32767.f, ly = p.sThumbLY / 32767.f;
            for (int k = 0; k < 3 && near3[k] && nd[k] < 60.f; k++) {
                CVector c = Chest(near3[k]), to = Normalised(c - cam, d);
                float px = -1.f, py = -1.f;
                bool on = PixelOf(r, c, px, py) && px >= 0.f && px <= RsGlobal.maximumWidth && py >= 0.f && py <= RsGlobal.maximumHeight;
                Log("Aim:   not locked: ped %.1f m away (range %.0f), %.0f deg off the crosshair's line (cone 20), %s at %.2f %.2f of the screen, %s, %s; left stick %.2f %.2f",
                    nd[k], range, std::acos(std::fmin(1.f, std::fmax(-1.f, Dot(to, d)))) * 180.f / kPi, on ? "on screen" : "OFF screen",
                    px / RsGlobal.maximumWidth, py / RsGlobal.maximumHeight, Targetable(ped, near3[k], cam, range) ? "targetable" : "NOT targetable (range/sight)",
                    Lockable(c) ? "reachable" : "past the gun's reach", lx, ly);
                if (g_test.enabled)
                    Log("Aim:     (in a vehicle %d, sight clear %d, health %.0f)", near3[k]->bInVehicle ? 1 : 0,
                        CWorld::GetIsLineOfSightClear(cam, c, true, false, false, true, false, false, false) ? 1 : 0, near3[k]->m_fHealth);
            }
        }
        if (g_test.enabled && t) { // tests: which side the target is on (+ his left of the riding chest)
            CVector c = Chest(t);
            Log("Aim: target at %.1f %.1f, %.0f deg round from his chest (+ left); stick %s", c.x, c.y,
                a.haveChest ? ChestYaw(c) * 180.f / kPi : 0.f, StickWay(p, r, way) ? "pointed at it" : "centred");
        }
    } else if (!aiming && a.active) {
        Log("Aim: off (%d shots so far)", a.shots);
        CWeaponEffects::ClearCrossHair(0);
        a.targetRef = -1;
        a.beyondSince = 0;
    }
    bool starting = aiming && !a.active;
    a.active = aiming;
    g_api.set_input_filter(g_session, aiming ? 1u : 0u);
    a.zoom = std::fmin(1.f, std::fmax(0.f, a.zoom + (aiming ? dt / 0.2f : -dt / 0.25f)));
    a.arm = std::fmin(1.f, std::fmax(0.f, a.arm + (aiming ? dt / 0.3f : -dt / 0.35f))); // the arm rises and lowers softer than the zoom
    // A gun changing hands (AimBody shows it): it changes hands halfway; a
    // long gun, changing shoulders, takes a little longer.
    if (a.swap > 0.f) {
        float before = a.swap;
        a.swap += dt / (TwoHanded(a.weapon) ? 0.6f : 0.45f);
        if (before < 0.5f && a.swap >= 0.5f) a.gunHand = a.swapTo;
        if (a.swap >= 1.f) a.swap = 0.f, a.swappedUntil = GetTickCount64() + 800;
    }
    // GTA's reload of a gun with its own reload pose (AimBody): how far
    // through it is, aiming or not (letting go of RB doesn't stop a reload).
    if (gun && onBoard && ReloadAnimated(static_cast<int>(w.m_eWeaponType)) && w.m_nState == WEAPONSTATE_RELOADING) {
        unsigned now = CTimer::m_snTimeInMilliseconds;
        if (!a.reloadTotal) {
            a.reloadFrom = now;
            a.reloadTotal = std::max(300u, w.m_nTimeForNextShot > now ? w.m_nTimeForNextShot - now : 0u);
            // GTA's own reload animation for the gun (every weapon group's
            // anim 226), run over GTA's reload time; ApplyRig takes its arms.
            CWeaponInfo* wi = CWeaponInfo::GetWeaponInfo(w.m_eWeaponType, ped->GetWeaponSkill(w.m_eWeaponType));
            // Added over GTA's own animations as a partial one (test
            // 2026-10-11: blended in as a whole-body animation, the Desert
            // Eagle's reload blended out GTA's armed idle, and the long guns'
            // carry, which is GTA's idle pose, stayed in the reload's last
            // frame: gun up over his head).
            CAnimBlendAssociation* anim = RpAnimBlendClumpGetAssociation(ped->m_pRwClump, static_cast<unsigned>(kReloadAnim));
            if (!anim && wi && ped->m_pRwClump) anim = CAnimManager::AddAnimation(ped->m_pRwClump, wi->m_nAnimToPlay, kReloadAnim);
            float length = anim && anim->m_pHierarchy ? anim->m_pHierarchy->m_fTotalTime : 0.f;
            if (anim && length > 0.f) {
                anim->m_bPartial = 1;
                anim->m_bPlaying = 1;
                anim->m_fBlendAmount = 1.f;
                anim->m_fBlendDelta = 0.f;
                anim->m_fCurrentTime = 0.f;
                anim->m_fSpeed = length / (static_cast<float>(a.reloadTotal) / 1000.f);
                // Gone once it's done (GTA's flags 0x4/0x8: removed when it
                // fades out / when it finishes): GTA holds the reload until
                // its reload animation is 90% through, so one left behind
                // could hold the gun, and on foot it would hold his arms.
                anim->m_bFreezeLastFrame = 1; // ANIMATION_IS_BLEND_AUTO_REMOVE (plugin-sdk's name for bit 2)
                anim->m_bUnlockLastFrame = 1; // ANIMATION_IS_FINISH_AUTO_REMOVE (bit 3)
            }
            if (g_test.enabled) {
                Log("Aim: reloading weapon %d (%u ms); GTA's reload animation (group %u) %s, %.2f s long", static_cast<int>(w.m_eWeaponType), a.reloadTotal,
                    wi ? wi->m_nAnimToPlay : 0u, anim ? "playing" : "NOT FOUND", length);
            }
        }
        a.reload = std::fmin(1.f, static_cast<float>(now - a.reloadFrom) / static_cast<float>(a.reloadTotal));
        // Never stuck: past GTA's reload time, the animation is put at its end
        // (GTA then finishes the reload).
        if (now > a.reloadFrom + a.reloadTotal + 600 && ped->m_pRwClump) {
            CAnimBlendAssociation* anim = RpAnimBlendClumpGetAssociation(ped->m_pRwClump, static_cast<unsigned>(kReloadAnim));
            if (anim && anim->m_pHierarchy && anim->m_fCurrentTime < anim->m_pHierarchy->m_fTotalTime) {
                anim->SetCurrentTime(anim->m_pHierarchy->m_fTotalTime);
                Log("Aim: weapon %d's reload ran over (%u ms); its animation put at its end", static_cast<int>(w.m_eWeaponType), now - a.reloadFrom);
            }
        }
    } else {
        if (a.reloadTotal) EndReloadAnim(ped); // done (or the gun put away): its animation fades out and goes
        a.reload = 0.f, a.reloadTotal = 0;
    }
    // Thrown weapons: GTA's wind-up and throw (UpdateThrow); finishes after RB.
    UpdateThrow(ped, w, aiming, lb, (pressed & XINPUT_GAMEPAD_LEFT_SHOULDER) != 0, onBoard, dt);
    // RB let go: a camera turned by free aim pans back to Skate's own, quickly
    // and eased (user 2026-10-11: "a quick, panning motion").
    if (!aiming && a.camTurn != 0.f) {
        a.camTurn *= std::exp(-dt / 0.1f);
        if (std::fabs(a.camTurn) < 0.002f) a.camTurn = 0.f;
    }
    if (!aiming) return; // the arm comes down toward the last point
    auto axis = [](SHORT v) {
        float x = std::fmax(-1.f, v / 32767.f);
        return std::fabs(x) < 0.25f ? 0.f : (x - std::copysign(0.25f, x)) / 0.75f;
    };
    float rx = axis(p.sThumbRX), ry = axis(p.sThumbRY), stick = std::hypot(rx, ry);
    CPed* t = AimTarget();
    if (a.targetRef >= 0 && (!t || !Targetable(ped, t, cam, range * 1.2f))) { // dead, gone or out of sight
        FreeAimAt(r, a.point);
        a.targetRef = -1;
        t = nullptr;
        CWeaponEffects::ClearCrossHair(0);
    }
    if (t && stick > 0.5f) { // the stick pulls off the target: free aim from it
        FreeAimAt(r, Chest(t));
        a.droppedRef = a.targetRef;
        a.droppedUntil = GetTickCount64() + 700;
        a.targetRef = -1;
        t = nullptr;
        CWeaponEffects::ClearCrossHair(0);
    }
    if (!t) {
        // The stick moves GTA's crosshair over the screen (the camera stays Skate's).
        // Full stick: kCrosshairSpeed screens a second (0.5 was 34.5 deg/s at
        // the aiming FOV; user 2026-10-11: "another 10 degrees per second").
        float wantX = a.sx + rx * std::fabs(rx) * kCrosshairSpeed * dt;
        a.sx = std::fmin(std::fmax(wantX, kAimEdge), 1.f - kAimEdge);
        // Pushed on past the left or right edge, the camera turns instead, by
        // the angle the crosshair would have moved (the same speed; user
        // 2026-10-11): what was past the edge comes round to it.
        if (wantX != a.sx) {
            float py = a.sy * RsGlobal.maximumHeight;
            CVector at = RayThrough(r, a.sx * RsGlobal.maximumWidth, py), past = RayThrough(r, wantX * RsGlobal.maximumWidth, py);
            float turn = std::atan2(past.y, past.x) - std::atan2(at.y, at.x);
            while (turn > kPi) turn -= 2.f * kPi;
            while (turn < -kPi) turn += 2.f * kPi;
            // Half as fast again as the crosshair would have moved (user
            // 2026-10-11: "50% more camera rotation speed" only while it drags
            // the screen); the crosshair stays on the edge, so it follows.
            a.camTurn += turn * kEdgeTurnBoost;
            while (a.camTurn > kPi) a.camTurn -= 2.f * kPi;
            while (a.camTurn < -kPi) a.camTurn += 2.f * kPi;
        }
        a.sy = std::fmin(std::fmax(a.sy - ry * std::fabs(ry) * kCrosshairSpeed * dt, kAimEdge), 1.f - kAimEdge);
        CVector d = RayThrough(r, a.sx * RsGlobal.maximumWidth, a.sy * RsGlobal.maximumHeight);
        if (stick < 0.1f && g_cfg.lockOn == 0) { // AUTO lock-on: resting on someone locks on (MANUAL: only pressing RB does)
            t = FindTarget(ped, cam, d, 4.f * kPi / 180.f, range);
            if (t && !Lockable(Chest(t))) t = nullptr;
            CVector way;
            if (!t && StickWay(p, r, way)) { // or the left stick points at someone
                t = FindTargetByStick(ped, r, p, 30.f * kPi / 180.f, range);
                if (t && !Lockable(Chest(t))) t = nullptr;
            }
            if (t) a.targetRef = CPools::GetPedRef(t);
        }
        if (!t) {
            float reach = 60.f, skip = (ped->GetPosition() - cam).Magnitude(); // from CJ on, not the camera's side of him
            CVector from = cam + d * skip, to = cam + d * reach;
            CColPoint hit{};
            CEntity* entity = nullptr;
            a.point = CWorld::ProcessLineOfSight(from, to, hit, entity, true, true, true, true, false, false, false, true) ? hit.m_vecPoint : to;
        }
    }
    if (t) a.point = Chest(t);
    // Past what the gun can reach round to (MostReach) the arms stop at the
    // limit; locked on, shots wait for the target to come back round, and
    // after 1.5 s there the lock lets go (user 2026-10-10: option 2, option
    // 1 as the backup). A one-handed gun follows round on its own side.
    CVector reachPoint = a.point;
    float work = WorkSide(a.weapon, a.gunHand), reach = a.haveChest ? ReachAngle(a.point, work) : 0.f;
    float over = reach - MostReach(a.weapon);
    // A long gun braced in one shoulder can't swing round to that shoulder's
    // own side: past kLongGunOwnSide it holds there, and changes shoulders
    // at once (test 2026-10-11: rolling and turning, the target came round
    // behind the gun's side and the SPAS pointed 108 deg that way from the
    // left shoulder until the hand-over, 1.4 s later).
    float raw = a.haveChest ? ChestYaw(a.point) * work : 0.f;
    float under = CrossBody(a.weapon) && raw < -kLongGunOwnSide ? -kLongGunOwnSide - raw : 0.f;
    auto turnPoint = [&](float yaw) { // the same height, turned round his chest by `yaw`
        CVector h = a.point - a.chestPos;
        float dz = h.z;
        h.z = 0.f;
        return a.chestPos + TurnAbout(h, CVector(0.f, 0.f, 1.f), std::cos(yaw), std::sin(yaw)) + CVector(0.f, 0.f, dz);
    };
    // Akimbo: each arm stops at its own reach (AimBody) and fires only when it
    // can point at the target; between them they cover all round.
    if (a.twin) {
        over = under = 0.f;
        float y = a.haveChest ? ChestYaw(a.point) : 0.f; // each fires when its arm can point there (from his chest as turned)
        a.handCanFire[0] = TwinArmReaches(y, 1.f);
        a.handCanFire[1] = TwinArmReaches(y, -1.f);
    } else {
        a.handCanFire[0] = a.handCanFire[1] = true;
    }
    if (under > 0.f) reachPoint = turnPoint(under * work), over = 0.f;
    else if (over > 0.f) reachPoint = turnPoint(-over * work); // turned back round to the limit
    bool holdFire = (over > 0.f || under > 0.f) && t;
    ULONGLONG now = GetTickCount64();
    if (!holdFire) {
        a.beyondSince = 0;
    } else if (!a.beyondSince) {
        a.beyondSince = now;
    } else if (now - a.beyondSince >= 1500) {
        Log("Aim: lock let go (the target was past the gun's reach for 1.5 s, %.0f deg round)", reach * 180.f / kPi);
        a.droppedRef = a.targetRef;
        a.droppedUntil = now + 700;
        a.targetRef = -1;
        a.beyondSince = 0;
        t = nullptr;
        CWeaponEffects::ClearCrossHair(0);
    }
    // The arm glides after the aim (a new lock, a target falling) instead of snapping.
    a.armPoint = starting || !a.havePoint ? reachPoint : a.armPoint + (reachPoint - a.armPoint) * (1.f - std::exp(-dt / 0.08f));
    a.havePoint = true;
    a.dir = Normalised(a.point - (a.haveHand ? a.hand : ped->GetPosition()), r.fwd);
    // The gun aims from the hand (long guns: the shoulder) on the target's
    // side of his body (user 2026-10-10: it pointed "behind you" across
    // him), locked on or not; a little either side of straight ahead (or
    // straight behind) it stays where it is.
    // After a hand-over it stays put a moment, and the target must be well
    // over the other side to go back (user's log: three swaps in a second).
    if (SwapsHands(a.weapon) && !a.twin && a.haveChest && a.swap <= 0.f && a.reload <= 0.f && (GetTickCount64() >= a.swappedUntil || under > 0.f) && !g_skitch.holding) { // skitching: the gun stays in the free hand; none mid-reload
        // A long gun goes the other way: the hand on the target's side holds
        // the foregrip and the gun lies across his chest from the far
        // shoulder (photos 2026-10-10: shouldered on the target's side, its
        // stock went out through his back and the other hand couldn't reach).
        float side = Dot(Normalised(a.point - a.chestPos, a.chestRight), a.chestRight);
        if (CrossBody(a.weapon)) side = -side;
        int want = side < -0.3f ? 1 : side > 0.3f ? 0 : a.gunHand;
        // A one-handed gun aimed within kKeepHandAround of the way he's
        // travelling keeps its hand (user 2026-10-13: aiming ahead, a little
        // left or right, handed the Desert Eagle over every time: riding
        // Regular, ahead is his LEFT side and GTA gives the gun to his right
        // hand). Standing still: the board's line, the end nearer the aim.
        // Past it, the hand on the target's side at once: the dead zone round
        // his chest's front (+-0.3) shrinks to +-0.1, as his chest faces ~48
        // deg off his way of travel and 0.3 held the hand-over to 65 deg.
        if (!CrossBody(a.weapon)) want = side < -0.1f ? 1 : side > 0.1f ? 0 : a.gunHand;
        if (!CrossBody(a.weapon)) {
            float off = OffTravel(a.point);
            if (a.keepHand < 0.f || off > kKeepHandMost + 0.2f) { // a new limit each time the aim comes (back) near his way of travel
                static std::mt19937 rng{std::random_device{}()};
                char forcedKeep[16]; // tests: SK_KEEP_HAND degrees
                a.keepHand = g_test.enabled && GetEnvironmentVariableA("SK_KEEP_HAND", forcedKeep, sizeof forcedKeep) && forcedKeep[0]
                                 ? static_cast<float>(atof(forcedKeep)) * kPi / 180.f
                                 : std::uniform_real_distribution<float>(kKeepHandLeast, kKeepHandMost)(rng);
            }
            if (want != a.gunHand && off <= a.keepHand) {
                if (!a.keptLogged)
                    Log("Aim: weapon %d stays in the %s hand (%.0f deg off his way of travel; this time handed over past %.0f)", a.weapon, a.gunHand ? "left" : "right",
                        off * 180.f / kPi, a.keepHand * 180.f / kPi);
                a.keptLogged = true;
                want = a.gunHand;
            } else if (want != a.gunHand) {
                a.keptLogged = false;
                Log("Aim:   %.0f deg off his way of travel (limit %.0f): hand-over", off * 180.f / kPi, a.keepHand * 180.f / kPi);
                a.keepHand = -1.f; // the next stretch picks again
            }
        }
        char forced[32]; // test photos: SK_PISTOL_HAND 0/1 picks the hand
        if (g_test.enabled && GetEnvironmentVariableA("SK_PISTOL_HAND", forced, sizeof forced) && forced[0] != '-') want = forced[0] == '1' ? 1 : 0;
        if (want != a.gunHand) {
            a.swap = 0.001f;
            a.swapTo = want;
            Log("Aim: weapon %d to the %s hand", a.weapon, want ? "left" : "right");
        }
    }
    // No shot while the gun changes hands, the arm is still coming up or the
    // locked target is round past the gun's reach.
    if (lb && a.swap <= 0.f && a.arm > 0.7f && !holdFire && !Throwable(a.weapon)) Shoot(ped, w, t, r); // thrown ones: UpdateThrow
    else if (!lb) a.blockedSince = 0, a.blockedLogged = false;
    if (g_test.enabled && GetEnvironmentVariableA("SK_AIM_TRACE", env, sizeof env) && env[0] == '1') { // what the crosshair and camera do (tests)
        Log("Aim trace: cam %.2f %.2f %.2f fwd z %.3f, crosshair %.3f %.3f, aim point z %.2f, stick %.2f %.2f, %s, hand %d, %.0f deg round%s; camera turned %.1f deg, facing %.1f deg",
            cam.x, cam.y, cam.z, r.fwd.z, a.sx, a.sy, a.point.z, rx, ry, t ? "locked" : "free", a.gunHand, reach * 180.f / kPi, holdFire ? " (holding fire)" : "",
            a.camTurn * 180.f / kPi, std::atan2(r.fwd.y, r.fwd.x) * 180.f / kPi);
    }
}

// After the world's turn (GTA clears a player's marker it didn't set):
// GTA's own lock-on marker on the target, coloured by its health as GTA does.
void MarkAimTarget() {
    if (!g_skate.active || !g_aim.active || g_replay.active) return; // (a replay: none; OpenReplay clears GTA's)
    CPed* t = AimTarget();
    if (!t) return;
    float health = std::fmin(std::fmax(t->m_fHealth / std::fmax(t->m_fMaxHealth, 1.f), 0.f), 1.f);
    CVector at = Chest(t);
    float size = 1.f - (at - g_skate.ped->GetPosition()).Magnitude() * 0.02f;
    CWeaponEffects::MarkTarget(0, at, static_cast<unsigned char>((1.f - health) * 255.f), static_cast<unsigned char>(health * 255.f), 0, 255,
                               size, 0);
}

// Free aim (no target): the game's own circle crosshair, exactly as
// CHud::DrawCrossHairs draws it when aiming on foot: GTA's
// GetWeaponRadiusOnScreen for its size (the gun's accuracy and range, grown
// by each shot and settling back), four M16 quarters, a dot at its tightest.
void DrawAimCrosshair() {
    if (!g_skate.active || !g_aim.active || AimTarget() || !g_skate.ped) return;
    float radius = g_skate.ped->GetWeaponRadiusOnScreen();
    float hx = 64.f * radius / 2.f * RsGlobal.maximumWidth / 640.f, hy = 64.f * radius / 2.f * RsGlobal.maximumHeight / 448.f;
    CRGBA white(255, 255, 255, 255);
    RwRenderStateSet(rwRENDERSTATETEXTUREFILTER, reinterpret_cast<void*>(rwFILTERLINEAR));
    RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, reinterpret_cast<void*>(FALSE));
    CSprite2d& s = CHud::Sprites[HUDSPRITE_SITEM16];
    float x = g_aim.sx * RsGlobal.maximumWidth, y = g_aim.sy * RsGlobal.maximumHeight;
    if (radius == 0.2f) CSprite2d::DrawRect(CRect(x - 1.f, y - 1.f, x + 1.f, y + 1.f), white);
    // GTA's M16 sight is one quarter of the circle, drawn four times: the
    // texture's (0,0) corner is the circle's outer corner, its (0,1) the
    // tick on the vertical axis, its (1,0) the tick on the horizontal axis,
    // (1,1) the middle. (Swapping the rect's edges alone drew it inside out.)
    CRect r;
    for (int q = 0; q < 4; q++) {
        float sxq = q & 1 ? 1.f : -1.f, syq = q & 2 ? 1.f : -1.f;
        r.left = x + sxq * hx, r.right = x;  // outer edge, middle
        r.top = y + syq * hy, r.bottom = y;
        s.Draw(r, white, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 1.f, 1.f); // corners: left-top, right-top, left-bottom, right-bottom
    }
    RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, reinterpret_cast<void*>(TRUE));
}

// ------------------------------------------------------ replay clip effects
// Skate 3's clip effects (its Edit Clip "Effect" list: 80's, Copper,
// CrazyFishEye, Distress, Experimental, Grayscale, Negative, None, Sepia,
// Smog, Pastel, Bronze, Western: only the names are in its data, the looks
// are ours). The frame drawn so far (the world, the X-ray) is copied into a
// texture and drawn back over the screen through a small pixel shader per
// effect, compiled at first use by Windows' own d3dcompiler_47.dll (in every
// Windows 8.1 and later); without it, clips play without effects.
const char* const kReplayEffectNames[] = {"None", "80's", "Bronze", "Copper", "CrazyFishEye", "Distress", "Experimental",
                                          "Grayscale", "Negative", "Pastel", "Sepia", "Smog", "Western"};
constexpr int kReplayEffects = static_cast<int>(std::size(kReplayEffectNames));

const char kReplayEffectHlsl[] = R"(
sampler2D frame : register(s0);
float4 info : register(c0); // x: seconds, y: strength, z: 1 / width, w: 1 / height
float4 film : register(c1); // Distress: x the flicker, y where the scratches are
float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float hash(float2 p) { return frac(sin(dot(p, float2(12.9898, 78.233)) + info.x) * 43758.5453); }
float vignette(float2 uv, float k) { float2 d = uv - 0.5; return saturate(1.0 - dot(d, d) * k); }
float4 main(float2 uv : TEXCOORD0) : COLOR {
    float3 src = tex2D(frame, uv).rgb;
    float3 c = src;
#if EFFECT == 1   // 80's: warm, saturated, a magenta lift, scanlines, soft corners
    float l = luma(c);
    c = lerp(l.xxx, c, 1.35) * float3(1.08, 0.95, 1.05) + float3(0.04, 0.0, 0.05);
    c *= 0.93 + 0.07 * sin(uv.y / info.w * 3.14159);
    c *= vignette(uv, 1.2);
#elif EFFECT == 2 // Bronze: yellow-brown, contrasty
    c = saturate((luma(c) * float3(1.15, 0.92, 0.55) - 0.5) * 1.2 + 0.5);
#elif EFFECT == 3 // Copper: orange-brown
    c = luma(c) * float3(1.2, 0.75, 0.5);
#elif EFFECT == 4 // CrazyFishEye: barrel distortion
    float2 d = uv - 0.5;
    float2 p = 0.5 + d * (0.72 + 1.1 * dot(d, d));
    c = tex2D(frame, p).rgb * vignette(uv, 1.0);
    if (p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0) c = 0.0;
#elif EFFECT == 5 // Distress: worn film: faded, grain, flicker, scratches, dark corners
    c = lerp(luma(c).xxx, c, 0.35) * float3(1.0, 0.97, 0.9);
    c += (hash(uv * 517.0) - 0.5) * 0.16;
    c *= film.x;
    float s = step(0.996, frac(sin(floor(uv.x * 300.0) * 91.7 + film.y) * 43758.5));
    c = lerp(c, 0.85, s * 0.5);
    c *= vignette(uv, 2.2);
#elif EFFECT == 6 // Experimental: the colours swapped round and split apart
    c = float3(tex2D(frame, uv + float2(info.z * 6.0, 0.0)).g, src.b, tex2D(frame, uv - float2(info.z * 6.0, 0.0)).r);
#elif EFFECT == 7 // Grayscale
    c = luma(c).xxx;
#elif EFFECT == 8 // Negative
    c = 1.0 - c;
#elif EFFECT == 9 // Pastel: light, soft, low contrast
    c = lerp(lerp(luma(c).xxx, c, 0.6) * 0.7 + 0.28, float3(1.0, 0.92, 0.96), 0.08);
#elif EFFECT == 10 // Sepia
    c = float3(dot(c, float3(0.393, 0.769, 0.189)), dot(c, float3(0.349, 0.686, 0.168)), dot(c, float3(0.272, 0.534, 0.131)));
#elif EFFECT == 11 // Smog: softened, a greenish grey haze
    float2 o = float2(info.z, info.w) * 2.0;
    float3 b = (tex2D(frame, uv + o).rgb + tex2D(frame, uv - o).rgb + tex2D(frame, uv + float2(-o.x, o.y)).rgb + tex2D(frame, uv + float2(o.x, -o.y)).rgb) * 0.25;
    c = lerp(lerp(luma(b).xxx, b, 0.4), float3(0.55, 0.58, 0.48), 0.3);
#elif EFFECT == 12 // Western: dusty yellow, contrasty, dark edges
    c = saturate((lerp(luma(c).xxx, c, 0.45) * float3(1.12, 1.0, 0.7) - 0.45) * 1.3 + 0.45) * vignette(uv, 1.8);
#endif
    return float4(lerp(src, saturate(c), info.y), 1.0);
}
)";

struct ReplayEffects {
    bool loaded = false;
    pD3DCompile compile = nullptr;
    IDirect3DPixelShader9* shader[kReplayEffects] = {};
    bool failed[kReplayEffects] = {};
    IDirect3DTexture9* frame = nullptr; // the screen copied (D3DPOOL_DEFAULT: released on a device loss)
    UINT width = 0, height = 0;
    D3DFORMAT format = D3DFMT_UNKNOWN;
    IDirect3DStateBlock9* states = nullptr;
} g_replayFx;

void ReleaseReplayEffects() { // before a device reset (the shaders survive one)
    if (g_replayFx.frame) g_replayFx.frame->Release(), g_replayFx.frame = nullptr;
    if (g_replayFx.states) g_replayFx.states->Release(), g_replayFx.states = nullptr;
}

IDirect3DPixelShader9* ReplayEffectShader(IDirect3DDevice9* device, int effect) {
    ReplayEffects& fx = g_replayFx;
    if (effect <= 0 || effect >= kReplayEffects || fx.failed[effect]) return nullptr;
    if (fx.shader[effect]) return fx.shader[effect];
    if (!fx.loaded) {
        fx.loaded = true;
        HMODULE dll = LoadLibraryW(L"d3dcompiler_47.dll");
        fx.compile = dll ? reinterpret_cast<pD3DCompile>(GetProcAddress(dll, "D3DCompile")) : nullptr;
        if (!fx.compile) Log("Replay effects: d3dcompiler_47.dll not found: clips play without effects");
    }
    fx.failed[effect] = true; // until it's made
    if (!fx.compile) return nullptr;
    char number[8];
    snprintf(number, sizeof number, "%d", effect);
    const D3D_SHADER_MACRO macros[] = {{"EFFECT", number}, {nullptr, nullptr}};
    ID3DBlob *code = nullptr, *errors = nullptr;
    for (const char* target : {"ps_2_0", "ps_2_a", "ps_2_b"}) { // the plainest that fits
        if (SUCCEEDED(fx.compile(kReplayEffectHlsl, sizeof kReplayEffectHlsl - 1, "replay_effect", macros, nullptr, "main", target,
                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors))) {
            break;
        }
        if (errors) Log("Replay effects: %s for %s: %s", kReplayEffectNames[effect], target, static_cast<const char*>(errors->GetBufferPointer())), errors->Release(), errors = nullptr;
    }
    if (!code) return nullptr;
    if (SUCCEEDED(device->CreatePixelShader(static_cast<const DWORD*>(code->GetBufferPointer()), &fx.shader[effect]))) fx.failed[effect] = false;
    else Log("Replay effects: %s: the graphics card took no pixel shader", kReplayEffectNames[effect]);
    code->Release();
    return fx.shader[effect];
}

// RenderWare's own 2D vertex (RwIm2DVertex: XYZRHW, a colour, UV): drawn in
// another layout, RenderWare (which only sets its layout when it thinks it
// changed) drew its next 2D boxes in ours, colourless: the timeline's panel
// vanished under an effect (test 2026-10-12).
struct FxVertex {
    float x, y, z, rhw;
    D3DCOLOR colour;
    float u, v;
};
constexpr DWORD kFxFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

void SetReplayEffectStates(IDirect3DDevice9* device) {
    device->SetVertexShader(nullptr);
    device->SetFVF(kFxFvf);
    device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    device->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetRenderState(D3DRS_FOGENABLE, FALSE);
    device->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
}

// The clip's effect over the screen drawn so far (DrawReplay, before its own screen).
void DrawReplayEffect(int effect) {
    ReplayEffects& fx = g_replayFx;
    auto* device = static_cast<IDirect3DDevice9*>(GetD3DDevice());
    IDirect3DPixelShader9* shader = device ? ReplayEffectShader(device, effect) : nullptr;
    if (!shader) return;
    IDirect3DSurface9* target = nullptr;
    if (FAILED(device->GetRenderTarget(0, &target)) || !target) return;
    D3DSURFACE_DESC desc{};
    target->GetDesc(&desc);
    if (fx.frame && (fx.width != desc.Width || fx.height != desc.Height || fx.format != desc.Format)) ReleaseReplayEffects();
    if (!fx.frame) {
        if (FAILED(device->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, desc.Format, D3DPOOL_DEFAULT, &fx.frame, nullptr))) {
            fx.frame = nullptr;
            target->Release();
            return;
        }
        fx.width = desc.Width, fx.height = desc.Height, fx.format = desc.Format;
    }
    IDirect3DSurface9* copy = nullptr;
    bool copied = SUCCEEDED(fx.frame->GetSurfaceLevel(0, &copy)) && SUCCEEDED(device->StretchRect(target, nullptr, copy, nullptr, D3DTEXF_NONE));
    if (copy) copy->Release();
    target->Release();
    if (!copied) return;
    if (!fx.states) { // as the board's: made once, captures what RenderWare had and puts it back
        if (SUCCEEDED(device->BeginStateBlock())) {
            SetReplayEffectStates(device);
            device->SetPixelShader(nullptr);
            device->SetTexture(0, nullptr);
            // DrawPrimitiveUP unbinds stream 0; RenderWare, believing its buffer
            // still bound, drew its next 2D boxes from nothing (the timeline's
            // panel vanished under an effect, test 2026-10-12): put back after.
            device->SetStreamSource(0, nullptr, 0, 0);
            const float zero[8] = {};
            device->SetPixelShaderConstantF(0, zero, 2);
            if (FAILED(device->EndStateBlock(&fx.states))) fx.states = nullptr;
        }
        if (!fx.states) return;
    }
    if (FAILED(fx.states->Capture())) return;
    SetReplayEffectStates(device);
    device->SetPixelShader(shader);
    device->SetTexture(0, fx.frame);
    float w = static_cast<float>(fx.width), h = static_cast<float>(fx.height);
    float seconds = static_cast<float>(GetTickCount64() % 100000) / 1000.f;
    // c1 (Distress): the film's flicker and where its scratches are, worked out here (in the shader they took it past ps_2_0's 64 instructions)
    const float info[8] = {seconds, 1.f, 1.f / w, 1.f / h, 0.95f + 0.05f * std::sin(seconds * 37.f), std::floor(seconds * 12.f) * 13.1f, 0.f, 0.f};
    device->SetPixelShaderConstantF(0, info, 2);
    const D3DCOLOR white = 0xFFFFFFFF;
    FxVertex quad[4] = {{-0.5f, -0.5f, 0.f, 1.f, white, 0.f, 0.f}, {w - 0.5f, -0.5f, 0.f, 1.f, white, 1.f, 0.f},
                        {-0.5f, h - 0.5f, 0.f, 1.f, white, 0.f, 1.f}, {w - 0.5f, h - 0.5f, 0.f, 1.f, white, 1.f, 1.f}};
    device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(FxVertex));
    fx.states->Apply();
}

// --------------------------------------------------------- replay playback
// The cameras, in Skate 3's own order ("Choose your camera": Game, Follow,
// Tripod, Free; its help: Follow "always points at and follows your skater
// ... angle, distance, zoom, and where on the skater's body", Tripod "always
// points at your skater but remains in one spot", Free "a stationary camera
// that you can point at anything", both "switch to Game Camera" when he's
// too far), then its four instant-replay camera graphs, named by their
// ground shots (ReplayLeft/Top/Right/Reverse). Engine cameras: 0 the game
// camera as it was, 1-4 the graphs.
enum ReplayCam { kCamGame, kCamFollow, kCamTripod, kCamFree, kCamLeft, kCamTop, kCamRight, kCamReverse, kReplayCams };
const char* const kReplayCameraNames[kReplayCams] = {"Game Camera", "Follow Camera", "Tripod Camera", "Free Camera",
                                                     "Replay Left", "Replay Top", "Replay Right", "Replay Reverse"};
const char* const kReplayBodyNames[4] = {"Board", "Hips", "Chest", "Head"};
constexpr float kReplayCamReach = 40.f; // m: Tripod/Free beyond this from him show the Game Camera (Skate 3 does; its distance isn't in its data)
constexpr float kReplayOwnFov = 70.f;   // GTA degrees: Follow/Tripod/Free before zoom
// Clips (step 5): their speeds, and how close markers and the In / Out
// points may be (Skate 3 refuses closer: "Too close to another Marker or
// In/Out Point!"; its distance isn't in its data: ours, 0.25 s).
const float kClipSpeeds[] = {0.25f, 0.5f, 1.f, 1.5f, 2.f};
constexpr float kMarkerGap = 15.f;      // ticks
constexpr float kOnMarker = 6.f;        // ticks: the cursor this near a marker is on it (X deletes it)

int EngineCamera(int camera) {
    return camera == kCamGame ? 0 : camera >= kCamLeft ? camera - kCamLeft + 1 : -1;
}

// An engine camera's every tick (sk_replay_cameras), into `out`.
bool FilmReplay(int engineCamera, std::vector<SkReplayCamera>& out, const char* name) {
    std::vector<SkReplayCamera> cams(g_replay.span + 8);
    ULONGLONG t0 = GetTickCount64();
    int n = g_api.replay_cameras(g_session, engineCamera, cams.data(), static_cast<uint32_t>(cams.size()));
    if (n <= 0) {
        Log("Replay: %s failed: %s", name, n < 0 ? g_api.last_error() : "nothing recorded");
        return false;
    }
    cams.resize(std::min(static_cast<size_t>(n), cams.size()));
    out = std::move(cams);
    Log("Replay: %s, %d ticks filmed in %llu ms", name, n, GetTickCount64() - t0);
    return true;
}

// An engine camera's film, filmed the first time it's wanted (nullptr: failed).
const std::vector<SkReplayCamera>* Film(int engineCamera) {
    Replay& r = g_replay;
    if (engineCamera < 0 || engineCamera > 4) return nullptr;
    std::vector<SkReplayCamera>& film = r.films[engineCamera];
    if (film.empty() && !FilmReplay(engineCamera, film, kReplayCameraNames[engineCamera == 0 ? kCamGame : kCamLeft + engineCamera - 1])) return nullptr;
    return &film;
}

// A recorded tick's camera, blended between ticks.
bool EnginePose(const std::vector<SkReplayCamera>& cams, double tick, CamPose& out) {
    if (cams.empty()) return false;
    double i = std::fmin(std::fmax(tick - static_cast<double>(cams[0].tick), 0.), static_cast<double>(cams.size() - 1));
    size_t i0 = static_cast<size_t>(i), i1 = std::min(i0 + 1, cams.size() - 1);
    float w = static_cast<float>(i - static_cast<double>(i0));
    const SkReplayCamera &a = cams[i0], &b = cams[i1];
    auto v = [&](const float* p, const float* q) { return CVector(p[0] + (q[0] - p[0]) * w, p[1] + (q[1] - p[1]) * w, p[2] + (q[2] - p[2]) * w); };
    out.pos = v(a.position, b.position);
    out.fwd = Normalised(v(a.forward, b.forward), CVector(0.f, 1.f, 0.f));
    out.up = Normalised(v(a.up, b.up), CVector(0.f, 0.f, 1.f));
    out.fov = GameFov(a.fov + (b.fov - a.fov) * w);
    return std::isfinite(out.pos.x + out.pos.y + out.pos.z) && out.fov > 1.f;
}

// The clip a moment (ticks from `first`) is in, and its number.
size_t ClipIndexAt(float t) {
    const Replay& r = g_replay;
    size_t i = static_cast<size_t>(std::upper_bound(r.markers.begin(), r.markers.end(), t) - r.markers.begin());
    return std::min(i, r.clips.size() - 1);
}
ReplayClip& ClipAt(float t) {
    return g_replay.clips[ClipIndexAt(t)];
}
ReplayClip& CurrentClip() {
    return ClipAt(g_replay.t);
}

// Every word of the replay's screen starts with a capital (user 2026-10-12:
// "Capitalize the first letter of every word in the UI"); button icons
// ({A}, {LT}...) are left as they are.
std::string TitleCase(std::string s) {
    bool start = true, icon = false;
    for (char& ch : s) {
        if (ch == '{') icon = true;
        if (!icon && start && ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
        if (ch == '}') icon = false;
        start = ch == ' ' || ch == '/' || ch == '(' || ch == '-';
    }
    return s;
}

// A short message on the replay's screen.
void ReplayNote(const std::string& text) {
    g_replay.note = TitleCase(text);
    g_replay.noteUntil = GetTickCount64() + 2200;
}

// Where he was at `tick` (his matrix's position).
bool ReplayPedAt(double tick, CVector& at, CVector* forward = nullptr) {
    const ReplayFrame *a, *b;
    float w;
    if (!ReplayFramesAt(tick, a, b, w)) return false;
    float c[12];
    Lerp12(a->ped, b->ped, w, c);
    at = CVector(c[9], c[10], c[11]);
    if (forward) *forward = CVector(c[3], c[4], c[5]);
    return true;
}

// Where on his body (`body`: 0 board, 1 hips, 2 chest, 3 head) Follow and
// Tripod point at `tick` (Skate 3: "where on the skater's body").
bool ReplayTargetAt(double tick, int body, CVector& out) {
    const Replay& r = g_replay;
    const ReplayFrame *a, *b;
    float w;
    if (!ReplayFramesAt(tick, a, b, w)) return false;
    auto bone = [&](int idx, CVector& p) {
        if (idx < 0 || idx >= a->bones || idx >= b->bones) return false;
        p = CVector(a->bone[idx][9] + (b->bone[idx][9] - a->bone[idx][9]) * w, a->bone[idx][10] + (b->bone[idx][10] - a->bone[idx][10]) * w,
                    a->bone[idx][11] + (b->bone[idx][11] - a->bone[idx][11]) * w);
        return true;
    };
    CVector p, q;
    switch (body) {
    case 0: // the board: between his ankles, a little lower
        if (bone(r.boneIdx[0], p) && bone(r.boneIdx[1], q)) return out = (p + q) * 0.5f - CVector(0.f, 0.f, 0.1f), true;
        break;
    case 1: if (bone(r.boneIdx[2], out)) return true; break;
    case 2: if (bone(r.boneIdx[3], out)) return true; break;
    case 3: if (bone(r.boneIdx[4], out)) return true; break;
    }
    return ReplayPedAt(tick, out);
}

// The way he was travelling at `tick` (radians, GTA's x/y), for Follow's angle.
float ReplayHeading(double tick) {
    CVector a, b, f;
    if (ReplayPedAt(tick - 15.0, a) && ReplayPedAt(tick + 15.0, b)) {
        CVector d = b - a;
        if (std::hypot(d.x, d.y) > 0.2f) return std::atan2(d.y, d.x);
    }
    return ReplayPedAt(tick, a, &f) ? std::atan2(f.y, f.x) : 0.f;
}

// A clip's Follow, Tripod or Free at `tick` (false: Tripod/Free too far from him: the Game Camera's).
bool OwnPose(const ReplayClip& clip, double tick, CamPose& out) {
    CVector target, him;
    if (!ReplayTargetAt(tick, clip.body, target) || !ReplayPedAt(tick, him)) return false;
    const CVector up(0.f, 0.f, 1.f);
    out.up = up, out.fov = kReplayOwnFov;
    if (clip.camera == kCamFollow) {
        const ReplayOwnCam& c = clip.follow;
        float yaw = ReplayHeading(tick) + kPi + c.yaw; // 0: behind him
        out.pos = target + CVector(std::cos(yaw), std::sin(yaw), 0.f) * (c.dist * std::cos(c.pitch)) + up * (c.dist * std::sin(c.pitch));
        out.fwd = Normalised(target - out.pos, CVector(0.f, 1.f, 0.f));
        return true;
    }
    const ReplayOwnCam& c = clip.camera == kCamTripod ? clip.tripod : clip.freeCam;
    if (!c.placed || (c.pos - him).Magnitude() > kReplayCamReach) return false;
    out.pos = c.pos;
    out.fwd = clip.camera == kCamTripod ? Normalised(target - c.pos, CVector(0.f, 1.f, 0.f))
                                        : CVector(std::cos(c.pitch) * std::cos(c.yaw), std::cos(c.pitch) * std::sin(c.yaw), std::sin(c.pitch));
    return true;
}

// The camera now showing (OnCameraProcessed): the clip it's in, with its
// zoom (a new clip cuts to its own camera, as Skate 3's do).
bool ReplayCameraPose(CamPose& out) {
    Replay& r = g_replay;
    if (!r.active || r.clips.empty()) return false;
    double tick = ReplayTick();
    const ReplayClip& clip = CurrentClip();
    int e = EngineCamera(clip.camera);
    const std::vector<SkReplayCamera>* film = e >= 0 ? Film(e) : nullptr;
    bool ok = e >= 0 ? film && EnginePose(*film, tick, out) : OwnPose(clip, tick, out);
    r.tooFar = e < 0 && !ok;
    if (!ok && (film = Film(0)) != nullptr) ok = EnginePose(*film, tick, out); // Skate 3: too far, the Game Camera
    if (!ok) return false;
    out.fov = std::fmin(std::fmax(out.fov * clip.zoom, 8.f), 120.f);
    r.shown = out, r.haveShown = true;
    return true;
}

// Follow/Tripod/Free start where the camera now showing is (Tripod/Free stay put after).
void PlaceOwnCamera(ReplayClip& clip) {
    Replay& r = g_replay;
    if (EngineCamera(clip.camera) >= 0) return;
    ReplayOwnCam& c = clip.camera == kCamFollow ? clip.follow : clip.camera == kCamTripod ? clip.tripod : clip.freeCam;
    CVector target;
    if (c.placed || !r.haveShown || !ReplayTargetAt(ReplayTick(), clip.body, target)) {
        if (!c.placed && clip.camera == kCamFollow) c = ReplayOwnCam{}, c.placed = true, c.pitch = 0.35f;
        return;
    }
    const CamPose& now = r.shown;
    c.pos = now.pos;
    c.yaw = std::atan2(now.fwd.y, now.fwd.x);
    c.pitch = std::asin(std::fmin(1.f, std::fmax(-1.f, now.fwd.z)));
    if (clip.camera == kCamFollow) { // round him from where it is
        CVector rel = now.pos - target;
        c.dist = std::fmin(std::fmax(rel.Magnitude(), 1.5f), 12.f);
        c.pitch = std::asin(std::fmin(1.f, std::fmax(-1.f, rel.z / std::fmax(rel.Magnitude(), 0.01f))));
        c.yaw = WrapPi(std::atan2(rel.y, rel.x) - ReplayHeading(ReplayTick()) - kPi);
    }
    c.placed = true;
}

// The clip the cursor is in changes to `camera` (Skate 3: one camera per clip).
bool LoadReplayCameras(int camera) {
    if (g_replay.clips.empty()) return false;
    camera = (camera % kReplayCams + kReplayCams) % kReplayCams;
    int e = EngineCamera(camera);
    if (e >= 0 && !Film(e)) return false;
    ReplayClip& clip = CurrentClip();
    clip.camera = camera;
    PlaceOwnCamera(clip);
    Log("Replay: clip %zu camera %s", ClipIndexAt(g_replay.t) + 1, kReplayCameraNames[camera]);
    return true;
}

// Whether a marker or an In / Out point may go at `t` (none within kMarkerGap of another).
bool MarkerFits(float t, bool ignoreIn = false, bool ignoreOut = false) {
    const Replay& r = g_replay;
    for (float m : r.markers)
        if (std::fabs(m - t) < kMarkerGap) return false;
    if (!ignoreIn && std::fabs(r.inPoint - t) < kMarkerGap) return false;
    if (!ignoreOut && std::fabs(r.outPoint - t) < kMarkerGap) return false;
    return true;
}

// X (Skate 3's "Place marker" / "Delete marker"): on a marker, it goes (the
// clips either side become one, the earlier one's camera kept); elsewhere a
// marker splits the clip there (both halves keep its camera, to change).
void PlaceOrDeleteMarker() {
    Replay& r = g_replay;
    for (size_t i = 0; i < r.markers.size(); i++) {
        if (std::fabs(r.markers[i] - r.t) <= kOnMarker) {
            r.markers.erase(r.markers.begin() + static_cast<std::ptrdiff_t>(i));
            r.clips.erase(r.clips.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            ReplayNote("Clip marker deleted");
            Log("Replay: clip marker %zu deleted (%zu clips)", i + 1, r.clips.size());
            return;
        }
    }
    if (r.t <= 0.f || r.t >= static_cast<float>(r.span - 1) || !MarkerFits(r.t)) {
        ReplayNote("Too close to another Marker or In/Out Point!"); // Skate 3's own words
        return;
    }
    size_t at = static_cast<size_t>(std::upper_bound(r.markers.begin(), r.markers.end(), r.t) - r.markers.begin());
    ReplayClip copy = r.clips[at];
    r.markers.insert(r.markers.begin() + static_cast<std::ptrdiff_t>(at), r.t);
    r.clips.insert(r.clips.begin() + static_cast<std::ptrdiff_t>(at) + 1, copy);
    ReplayNote("Clip marker placed");
    Log("Replay: clip marker at %.2f s (%zu clips)", r.t * g_replayPeriod, r.clips.size());
}

// R3 / L3: the cursor to the next / previous marker (Skate 3's "Skip to
// next marker"), else to the Out / In point.
void SkipToMarker(bool next) {
    Replay& r = g_replay;
    float to = next ? r.outPoint : r.inPoint;
    for (float m : r.markers) {
        if (next && m > r.t + 0.5f && m < to) to = m;
        if (!next && m < r.t - 0.5f && m > to) to = m;
    }
    r.t = to, r.playing = false;
}

void ReplaySaveCar(CVehicle* car,int recording=-1,bool standIn=false) {
    if(!car || !car->m_matrix) return;
    int ref=CPools::GetVehicleRef(car);
    auto& saved=g_replay.savedCars;
    if(std::any_of(saved.begin(),saved.end(),[&](const ReplayCar& c){return c.ref==ref;}))return;
    ReplayCar c{}; c.ref=ref; c.recRef=recording<0?ref:recording; c.standIn=standIn;
    CopyMatrix(*car->m_matrix,c.matrix);
    c.move=car->m_vecMoveSpeed; c.turn=car->m_vecTurnSpeed; c.visible=car->bIsVisible;
    c.createdBy=car->m_nCreatedBy; c.fadeOut=car->bFadeOut;
    car->m_nCreatedBy=MISSION_VEHICLE;
    saved.push_back(c);
}

// Peds in replays (option B part 2). Saved as they are when it opens.
void ReplaySavePed(CPed* p) {
    Replay& r = g_replay;
    int ref = CPools::GetPedRef(p);
    if (!p->m_matrix || !p->m_pRwClump || std::any_of(r.savedPeds.begin(), r.savedPeds.end(), [ref](const ReplaySavedPed& s) { return s.ref == ref; })) return;
    ReplaySavedPed s;
    s.ref = s.recRef = ref;
    CopyMatrix(*p->m_matrix, s.matrix);
    s.move = p->m_vecMoveSpeed;
    s.visible = p->bIsVisible;
    s.createdBy = p->m_nCreatedBy;
    s.fadeOut = p->bFadeOut;
    p->m_nCreatedBy = 3; // PED_GAME_MISSION (GTA's own replay's): never deleted by the crowd while it shows
    for (CAnimBlendAssociation* a = RpAnimBlendClumpGetFirstAssociation(p->m_pRwClump); a; a = RpAnimBlendGetNextAssociation(a))
        s.anims.push_back({a, a->m_fBlendAmount, a->m_fBlendDelta, a->m_fCurrentTime});
    r.savedPeds.push_back(std::move(s));
}

// GTA's animation `id` of `group` is in memory to add (any group: the peds'
// walk styles from animgrp.dat come after GTA's 118 built-in ones, test
// 2026-10-12: group 118 "man").
bool ReplayAnimReady(int group, int id) {
    auto* groups = *reinterpret_cast<CAnimBlendAssocGroup**>(0xB4EA34);
    const uint32_t count = *reinterpret_cast<uint32_t*>(0xB4EA28); // CAnimManager::ms_numAnimAssocDefinitions
    if (!groups || group < 0 || static_cast<uint32_t>(group) >= count) return false;
    const CAnimBlendAssocGroup& g = groups[group];
    if (!g.m_pAnimBlock || !g.m_pAnimBlock->bLoaded || !g.m_pAssociations) return false;
    if (id < g.m_nIdOffset || id >= g.m_nIdOffset + static_cast<int>(g.m_nNumAnimations)) return false;
    CAnimBlendStaticAssociation* s = CAnimManager::GetAnimAssociation(group, id);
    return s && s->m_pHeirarchy;
}

bool HasAssociation(RpClump* clump, CAnimBlendAssociation* want) {
    for (CAnimBlendAssociation* a = RpAnimBlendClumpGetFirstAssociation(clump); a; a = RpAnimBlendGetNextAssociation(a))
        if (a == want) return true;
    return false;
}

// A ped at a recorded moment: GTA's animations on it set to that moment's
// (each one's time and blend, between the two ticks either side when it's
// the same animation in both); the rest held at nothing. GTA's clock is held,
// so they stay as set until it draws him.
void ReplayPosePed(CPed* p, ReplaySavedPed& saved, const ReplayPed& a, const ReplayPed* b, float w) {
    RpClump* clump = p->m_pRwClump;
    CAnimBlendAssociation* used[kReplayPedAnims] = {};
    for (int k = 0; k < a.anims; k++) {
        const ReplayPedAnim& pa = a.anim[k];
        CAnimBlendAssociation* an = nullptr;
        for (CAnimBlendAssociation* x = RpAnimBlendClumpGetFirstAssociation(clump); x && !an; x = RpAnimBlendGetNextAssociation(x))
            if (x->m_nAnimId == pa.id && x->m_nAnimGroup == pa.group) an = x;
        if (!an) {
            if (!ReplayAnimReady(pa.group, pa.id)) continue; // its block isn't in memory now
            an = CAnimManager::AddAnimation(clump, pa.group, pa.id);
            if (!an) continue;
            saved.added.push_back(an);
        }
        float time = pa.time, blend = pa.blend;
        if (b) {
            for (int j = 0; j < b->anims; j++) {
                const ReplayPedAnim& pb = b->anim[j];
                if (pb.id != pa.id || pb.group != pa.group) continue;
                time = skate_replay::AnimationTime(pa.time,pb.time,an->m_pHierarchy ? an->m_pHierarchy->m_fTotalTime : 0.f,an->m_bLooped,w);
                blend += (pb.blend - pa.blend) * w;
            }
        }
        an->SetCurrentTime(time);
        an->m_fBlendAmount = blend;
        an->m_fBlendDelta = 0.f;
        used[k] = an;
    }
    if (std::all_of(std::begin(used), std::end(used), [](CAnimBlendAssociation* x) { return !x; })) return; // none could be set: left as it is (not a bind pose)
    for (CAnimBlendAssociation* x = RpAnimBlendClumpGetFirstAssociation(clump); x; x = RpAnimBlendGetNextAssociation(x)) {
        if (std::find(std::begin(used), std::end(used), x) != std::end(used)) continue;
        x->m_fBlendAmount = 0.f;
        x->m_fBlendDelta = 0.f;
    }
}

// Closing: each ped where it was, its animations as they were, the ones the
// replay added fading out by GTA's own auto-remove.
void ReplayRestorePeds() {
    Replay& r = g_replay;
    for (ReplaySavedPed& s : r.savedPeds) {
        CPed* p = CPools::GetPed(s.ref);
        if (!p || !p->m_matrix || !p->m_pRwClump) continue;
        if (s.standIn) { // made by the replay: gone again
            CPopulation::RemovePed(p);
            continue;
        }
        SetMatrix(*p->m_matrix, s.matrix);
        p->m_vecMoveSpeed = s.move;
        p->bIsVisible = s.visible;
        p->m_nCreatedBy = s.createdBy;
        p->bFadeOut = s.fadeOut;
        for (const ReplaySavedAnim& sa : s.anims) {
            if (!HasAssociation(p->m_pRwClump, sa.a)) continue;
            sa.a->m_fBlendAmount = sa.amount;
            sa.a->m_fBlendDelta = sa.delta;
            sa.a->SetCurrentTime(sa.time);
        }
        for (CAnimBlendAssociation* a : s.added) {
            if (!HasAssociation(p->m_pRwClump, a)) continue;
            a->m_fBlendAmount = 0.f;
            a->m_fBlendDelta = -1.f;
            a->m_bFreezeLastFrame = 1; // ANIMATION_IS_BLEND_AUTO_REMOVE (plugin-sdk's name)
        }
        p->UpdateRwMatrix();
        p->UpdateRwFrame();
        p->RemoveAndAdd();
    }
    r.savedPeds.clear();
    for (int ref : r.extraPeds) // made by GTA while it showed (kept hidden then)
        if (CPed* p = CPools::GetPed(ref)) p->bIsVisible = true;
    for (int ref : r.extraCars)
        if (CVehicle* car = CPools::GetVehicle(ref)) car->bIsVisible = true;
    r.extraPeds.clear(), r.extraCars.clear();
    CPopulation::PedDensityMultiplier = r.savedPedDensity;
    CCarCtrl::CarDensityMultiplier = r.savedCarDensity;
}

// Each replay frame: the crowd and traffic hold as they were (GTA goes by
// CJ's replayed spot); any ped or car GTA made since it opened is hidden.
void ReplayHoldCrowd() {
    Replay& r = g_replay;
    for (const ReplaySavedPed& s : r.savedPeds)
        if (CPed* p = CPools::GetPed(s.ref)) p->bFadeOut = s.fadeOut;
    for (const ReplayCar& c : r.savedCars)
        if (CVehicle* car = CPools::GetVehicle(c.ref)) car->bFadeOut = c.fadeOut;
    for (int i = 0; CPools::ms_pPedPool && i < CPools::ms_pPedPool->m_nSize; i++) {
        CPed* p = CPools::ms_pPedPool->GetAt(i);
        if (!p || p == g_skate.ped || !p->bIsVisible) continue;
        int ref = CPools::GetPedRef(p);
        if (std::find(r.openPeds.begin(), r.openPeds.end(), ref) != r.openPeds.end()) continue;
        p->bIsVisible = false;
        r.extraPeds.push_back(ref);
    }
    for (int i = 0; CPools::ms_pVehiclePool && i < CPools::ms_pVehiclePool->m_nSize; i++) {
        CVehicle* car = CPools::ms_pVehiclePool->GetAt(i);
        if (!car || !car->bIsVisible) continue;
        int ref = CPools::GetVehicleRef(car);
        if (std::find(r.openCars.begin(), r.openCars.end(), ref) != r.openCars.end()) continue;
        car->bIsVisible = false;
        r.extraCars.push_back(ref);
    }
}

void OpenReplay() {
    Replay& r = g_replay;
    if (r.active || !g_skate.active || !g_session) return;
    uint64_t first = 0;
    uint32_t span = 0;
    if (g_api.replay_span(g_session, &first, &span) != 0 || span < 30 || !r.count) {
        Message("Nothing To Replay Yet.");
        return;
    }
    r.first = first, r.span = span;
    float period = g_api.period(g_session);
    if (period > 0.f) g_replayPeriod = period;
    r.t = static_cast<float>(span - 1); // Skate 3: the timeline's right end is where the game was paused
    for (auto& film : r.films) film.clear();
    if (!Film(0)) {
        Message("The Replay Couldn't Be Made (See SanAnskateas.log).");
        return;
    }
    {   // his bones Follow and Tripod point at: ankles, hips, chest, head
        RpHAnimHierarchy* h = g_skate.ped && g_skate.ped->m_pRwClump ? GetAnimHierarchyFromSkinClump(g_skate.ped->m_pRwClump) : nullptr;
        const int ids[5] = {43, 53, 1, 4, 6};
        for (int k = 0; k < 5; k++) r.boneIdx[k] = h ? RpHAnimIDGetIndex(h, ids[k]) : -1;
    }
    r.markers.clear(); // one clip, all of it, the Game Camera
    r.clips.assign(1, ReplayClip{});
    r.inPoint = 0.f, r.outPoint = static_cast<float>(span - 1);
    r.menuOpen = r.hidden = false, r.menuRow = 0;
    r.noteUntil = 0;
    r.haveShown = false;
    HomRestoreTime(); // Hall of Meat's slow motion (its X-ray waits)
    g_hom.xrayFrom = 0;
    r.savedScale = CTimer::ms_fTimeScale;
    CTimer::ms_fTimeScale = kReplayFrozen;
    r.savedHud = CTheScripts::bDisplayHud;
    CTheScripts::bDisplayHud = false;
    r.savedRadar = CHud::bScriptDontDisplayRadar; // the HUD flag leaves the radar (test 2026-10-12)
    CHud::bScriptDontDisplayRadar = true;
    r.savedCars.clear(); // the cars it moves, as they are now (put back on closing)
    // Save all live traffic, including cars at earlier places along the route.
    // Missing traffic gets a model-correct temporary vehicle without the script
    // spawner's ClearSpaceForMissionEntity (which would delete nearby actors).
    for(int i=0;CPools::ms_pVehiclePool && i<CPools::ms_pVehiclePool->m_nSize;++i)
        if(auto* car=CPools::ms_pVehiclePool->GetAt(i)) ReplaySaveCar(car);
    struct MissingCar { int ref,model; const float* matrix; const uint8_t* colour; };
    std::vector<MissingCar> missingCars;
    for(size_t i=0;i<r.count;++i) {
        const auto& f=r.frames[(r.oldest+i)%r.frames.size()];
        for(int k=0;k<f.cars;++k) {
            auto* live=CPools::GetVehicle(f.carRef[k]);
            if(live && live->m_nModelIndex==f.carModel[k]) continue;
            if(std::any_of(missingCars.begin(),missingCars.end(),[&](const auto& c){return c.ref==f.carRef[k];}))continue;
            missingCars.push_back({f.carRef[k],f.carModel[k],f.car[k],f.carColour[k]});
        }
    }
    for(const auto& c:missingCars) CStreaming::RequestModel(c.model,0);
    if(!missingCars.empty()) CStreaming::LoadAllRequestedModels(false);
    int carsMade=0;
    for(const auto& c:missingCars) {
        if(CStreaming::ms_aInfoForModel[c.model].m_nLoadState!=LOADSTATE_LOADED ||
           CPools::ms_pVehiclePool->GetNoOfFreeSpaces()<=8)continue;
        auto* car=CCarCtrl::GetNewVehicleDependingOnCarModel(c.model,MISSION_VEHICLE);
        if(!car)continue;
        car->GetMatrix();
        SetMatrix(*car->m_matrix,c.matrix);
        car->m_nPrimaryColor=c.colour[0]; car->m_nSecondaryColor=c.colour[1];
        car->m_nTertiaryColor=c.colour[2]; car->m_nQuaternaryColor=c.colour[3];
        car->bUsesCollision=false; car->bApplyGravity=false; car->bDisableMoveForce=true;
        car->m_nStatus=STATUS_ABANDONED;
        car->UpdateRwMatrix(); car->UpdateRwFrame(); CWorld::Add(car);
        ReplaySaveCar(car,c.ref,true); ++carsMade;
    }
    if(!missingCars.empty()) Log("Replay: %d of %zu deleted vehicles stood in for",carsMade,missingCars.size());
    r.savedPeds.clear();
    std::vector<const ReplayPed*> missing; // recorded peds GTA has deleted since (skated away from: user 2026-10-12)
    for (size_t i = 0; i < r.count; i++) {
        const ReplayFrame& f = r.frames[(r.oldest + i) % r.frames.size()];
        for (int k = 0; k < f.npcs; k++) {
            const ReplayPed& rp = f.npc[k];
            CPed* p = CPools::GetPed(rp.ref);
            if (p && p != g_skate.ped && p->m_nModelIndex == rp.model) {
                ReplaySavePed(p);
            } else if (rp.model > 0 && missing.size() < kReplayStandIns &&
                       std::none_of(missing.begin(), missing.end(), [&](const ReplayPed* m) { return m->ref == rp.ref; })) {
                missing.push_back(&rp);
            }
        }
    }
    // Stand-ins: a ped of the same model for each, posed from the recording
    // as the real one would be, removed on closing.
    for (const ReplayPed* m : missing) CStreaming::RequestModel(m->model, 2);
    if (!missing.empty()) CStreaming::LoadAllRequestedModels(false);
    int standIns = 0;
    for (const ReplayPed* m : missing) {
        if (CStreaming::ms_aInfoForModel[m->model].m_nLoadState != LOADSTATE_LOADED ||
            CPools::ms_pPedPool->GetNoOfFreeSpaces()<=8) continue;
        CVector at(m->matrix[9], m->matrix[10], m->matrix[11]);
        CPed* p = CPopulation::AddPed(static_cast<ePedType>(m->type), static_cast<unsigned int>(m->model), at, false);
        if (!p || !p->m_matrix) continue;
        SetMatrix(*p->m_matrix, m->matrix);
        ReplaySavePed(p);
        if (r.savedPeds.empty() || r.savedPeds.back().ref != CPools::GetPedRef(p)) continue;
        r.savedPeds.back().recRef = m->ref;
        r.savedPeds.back().standIn = true;
        standIns++;
    }
    if (!missing.empty()) Log("Replay: %d of %zu deleted peds stood in for", standIns, missing.size());
    for (int i = 0; CPools::ms_pPedPool && i < CPools::ms_pPedPool->m_nSize; i++) {
        CPed* p = CPools::ms_pPedPool->GetAt(i);
        if (p && p != g_skate.ped && p->m_matrix) ReplaySavePed(p);
    }
    r.openPeds.clear(), r.openCars.clear(), r.extraPeds.clear(), r.extraCars.clear();
    for (int i = 0; CPools::ms_pPedPool && i < CPools::ms_pPedPool->m_nSize; i++)
        if (CPed* p = CPools::ms_pPedPool->GetAt(i)) r.openPeds.push_back(CPools::GetPedRef(p));
    for (int i = 0; CPools::ms_pVehiclePool && i < CPools::ms_pVehiclePool->m_nSize; i++)
        if (CVehicle* car = CPools::ms_pVehiclePool->GetAt(i)) r.openCars.push_back(CPools::GetVehicleRef(car));
    r.savedPedDensity = CPopulation::PedDensityMultiplier, r.savedCarDensity = CCarCtrl::CarDensityMultiplier;
    CPopulation::PedDensityMultiplier = 0.f; // no new crowd or traffic round his replayed spots
    CCarCtrl::CarDensityMultiplier = 0.f;
    SilenceSounds();
    // GTA's lock-on marker (user 2026-10-12: it showed in the replay, spinning
    // fast): taken away; MarkAimTarget doesn't put it back while it shows.
    // (ClearCrossHair only goes 400 ms later by GTA's clock, held in a replay:
    // CWeaponEffects::ClearCrossHairImmediately, 0x742CA0.)
    reinterpret_cast<void(__cdecl*)(int)>(0x742CA0)(0);
    std::copy(GtaTraces(), GtaTraces() + 16, r.savedTraces); // GTA's tracers now (the replay shows its own)
    r.hiddenProjectiles.clear(); // live rockets/grenades (held in the air now): the replay shows its own
    ReplayClearFx();
    r.shotsAt = static_cast<double>(r.first) + r.t;
    r.unlitFires.clear(); // live fires: their flames go (the replay shows the fires burning then), made again on closing
    for (int i = 0; i < 60; i++) {
        FireSlot& fire = GtaFires()[i];
        if (!(fire.flags & 1) || !fire.fx) continue;
        g_fxMan.DestroyFxSystem(fire.fx);
        fire.fx = nullptr;
        r.unlitFires.push_back(i);
    }
    for (int i = 0; i < 32; i++) {
        CObject* o = GtaProjectiles()[i];
        if (!GtaProjectileSlots()[i].active || !o) continue;
        r.hiddenProjectiles.push_back({o, o->bIsVisible});
        o->bIsVisible = false;
    }
    r.playing = false, r.speed = 0.f;
    r.buttons = 0xFFFF; // what's held now (BACK) isn't a press
    r.lastMs = GetTickCount64();
    r.active = true;
    int shotCount[kShotKinds] = {};
    for (const ReplayShot& s : r.shots) shotCount[s.kind]++;
    int projectileTicks = 0;
    for (size_t i = 0; i < r.count; i++) projectileTicks += r.frames[(r.oldest + i) % r.frames.size()].projectiles;
    Log("Replay opened: %u ticks (%.1f s) from tick %llu, %zu drawn, %zu cars, %zu peds, shots: %d guns fired, %d tracers, %d impacts, %d explosions, "
        "projectiles in %d ticks",
        span, span * g_replayPeriod, static_cast<unsigned long long>(first), r.count, r.savedCars.size(), r.savedPeds.size(), shotCount[kShotGun],
        shotCount[kShotTrace], shotCount[kShotImpact], shotCount[kShotBoom], projectileTicks);
}

void CloseReplay(const char* why) {
    Replay& r = g_replay;
    if (!r.active) return;
    r.active = false;
    CTimer::ms_fTimeScale = r.savedScale;
    CTheScripts::bDisplayHud = r.savedHud;
    CHud::bScriptDontDisplayRadar = r.savedRadar;
    ReplayRestorePeds();
    for (const ReplayCar& c : r.savedCars) {
        CVehicle* car = CPools::GetVehicle(c.ref);
        if (!car || !car->m_matrix) continue;
        if(c.standIn) { CWorld::Remove(car); delete car; continue; }
        SetMatrix(*car->m_matrix, c.matrix);
        car->m_vecMoveSpeed = c.move;
        car->m_vecTurnSpeed = c.turn;
        car->bIsVisible = c.visible;
        car->m_nCreatedBy = c.createdBy;
        car->bFadeOut = c.fadeOut;
        car->UpdateRwMatrix();
        car->UpdateRwFrame();
        car->RemoveAndAdd();
    }
    r.savedCars.clear();
    for (auto& film : r.films) film.clear(), film.shrink_to_fit();
    ReleaseReplayGuns();
    std::copy(r.savedTraces, r.savedTraces + 16, GtaTraces());
    ReplayClearFx();
    ReleaseReplayObjects();
    for (int i : r.unlitFires) { // GTA's own CFire::CreateFxSysForStrength(position, no entity matrix)
        FireSlot& fire = GtaFires()[i];
        if ((fire.flags & 1) && !fire.fx)
            reinterpret_cast<void(__thiscall*)(FireSlot*, const CVector&, RwMatrix*)>(0x539360)(&fire, fire.pos, nullptr);
    }
    r.unlitFires.clear();
    for (const auto& h : r.hiddenProjectiles) // still GTA's projectile: seen again
        if (std::find(GtaProjectiles(), GtaProjectiles() + 32, h.first) != GtaProjectiles() + 32) h.first->bIsVisible = h.second;
    r.hiddenProjectiles.clear();
    SilenceSounds(); // the live sounds start afresh (the replay's counters aren't the skater's)
    r.soundsOn = false;
    if (g_skate.ped) PlaceCJ(g_skate.ped);
    Log("Replay closed (%s)", why);
}

// CJ and the cars where they were at the replay's moment.
void ReplayPlaceWorld(CPlayerPed* ped) {
    ReplayHoldCrowd();
    const ReplayFrame *a, *b;
    float w;
    if (!ReplayFramesAt(ReplayTick(), a, b, w)) return;
    float c[12];
    Lerp12(a->ped, b->ped, w, c);
    SetMatrix(ped->GetMatrix(), c);
    ped->UpdateRwMatrix();
    ped->UpdateRwFrame();
    ped->RemoveAndAdd();
    for (const ReplayCar& saved : g_replay.savedCars) {
        CVehicle* car=CPools::GetVehicle(saved.ref);
        if(!car || !car->m_matrix)continue;
        int ia=-1,ib=-1;
        for(int k=0;k<a->cars;++k) if(a->carRef[k]==saved.recRef && a->carModel[k]==car->m_nModelIndex)ia=k;
        for(int k=0;k<b->cars;++k) if(b->carRef[k]==saved.recRef && b->carModel[k]==car->m_nModelIndex)ib=k;
        car->bIsVisible=ia>=0 && a->carVisible[ia];
        if(ia<0)continue;
        ReplayRoot(a->car[ia],ib<0?nullptr:b->car[ib],w,static_cast<double>(b->tick-a->tick),c);
        SetMatrix(*car->m_matrix,c);
        car->m_vecMoveSpeed=CVector(0.f,0.f,0.f); car->m_vecTurnSpeed=CVector(0.f,0.f,0.f);
        car->UpdateRwMatrix(); car->UpdateRwFrame(); car->RemoveAndAdd();
    }
    for (ReplaySavedPed& saved : g_replay.savedPeds) {
        CPed* p=CPools::GetPed(saved.ref);
        if(!p || !p->m_matrix || !p->m_pRwClump)continue;
        const ReplayPed *pa=nullptr,*pb=nullptr;
        for(int k=0;k<a->npcs;++k) if(a->npc[k].ref==saved.recRef && a->npc[k].model==p->m_nModelIndex)pa=&a->npc[k];
        for(int k=0;k<b->npcs;++k) if(b->npc[k].ref==saved.recRef && b->npc[k].model==p->m_nModelIndex)pb=&b->npc[k];
        p->bIsVisible=pa && pa->visible;
        if(!pa)continue;
        ReplayRoot(pa->matrix,pb?pb->matrix:nullptr,w,static_cast<double>(b->tick-a->tick),c);
        SetMatrix(*p->m_matrix,c);
        p->m_vecMoveSpeed=CVector(0.f,0.f,0.f);
        ReplayPosePed(p,saved,*pa,pb,w);
        p->UpdateRwMatrix(); p->UpdateRwFrame(); p->RemoveAndAdd();
    }
}

void ReplayRenderPed(CPed* ped) {
    if(!g_replay.active || ped==g_skate.ped || !ped->m_pRwClump)return;
    const ReplayFrame *a,*b; float w;
    if(!ReplayFramesAt(ReplayTick(),a,b,w))return;
    for(auto& saved:g_replay.savedPeds) {
        if(saved.ref!=CPools::GetPedRef(ped))continue;
        const ReplayPed *pa=nullptr,*pb=nullptr;
        for(int k=0;k<a->npcs;++k)if(a->npc[k].ref==saved.recRef)pa=&a->npc[k];
        for(int k=0;k<b->npcs;++k)if(b->npc[k].ref==saved.recRef)pb=&b->npc[k];
        if(!pa || pa->model!=ped->m_nModelIndex)return;
        ReplayPosePed(ped,saved,*pa,pb,w);
        RpAnimBlendClumpUpdateAnimations(ped->m_pRwClump,0.f,true);
        float root[12]; ReplayRoot(pa->matrix,pb?pb->matrix:nullptr,w,static_cast<double>(b->tick-a->tick),root);
        SetMatrix(ped->GetMatrix(),root); ped->UpdateRwMatrix(); ped->UpdateRwFrame();
        RpHAnimHierarchy* h=GetAnimHierarchyFromSkinClump(ped->m_pRwClump);
        if(h)RpHAnimHierarchyUpdateMatrices(h);
        return;
    }
}

// Test-only readback at the end of the 3D scene: checks what RenderWare
// actually drew against the recording, after GTA's PreRender and animation.
void ReplayAuditWorld() {
    if(!g_replay.active || !TestRunning())return;
    char enabled[32]{};
    if(!GetEnvironmentVariableA("SK_REPLAY_AUDIT",enabled,sizeof enabled) || enabled[0]!='1')return;
    static double last=-1.; double tick=ReplayTick();
    if(std::fabs(tick-last)<0.01)return; last=tick;
    const ReplayFrame *a,*b; float w;
    if(!ReplayFramesAt(tick,a,b,w))return;
    float maxPos=0.f,maxRw=0.f,maxBasis=0.f; int wrongVisibility=0,shownCars=0,shownPeds=0,missing=0,standins=0;
    auto compare=[&](CEntity* e,const float* matrix) {
        CVector want(matrix[9],matrix[10],matrix[11]);
        maxPos=std::max(maxPos,(e->GetPosition()-want).Magnitude());
        if(e->m_pRwObject) {
            auto* frame=static_cast<RwFrame*>(rwObjectGetParent(e->m_pRwObject));
            if(frame) {
                auto* rw=RwFrameGetLTM(frame);
                maxRw=std::max(maxRw,(CVector(rw->pos.x,rw->pos.y,rw->pos.z)-want).Magnitude());
                const RwV3d* cols[]={&rw->right,&rw->up,&rw->at};
                for(int k=0;k<3;++k) maxBasis=std::max(maxBasis,(CVector(cols[k]->x,cols[k]->y,cols[k]->z)-CVector(matrix[3*k],matrix[3*k+1],matrix[3*k+2])).Magnitude());
            }
        }
    };
    for(const auto& saved:g_replay.savedCars) {
        auto* car=CPools::GetVehicle(saved.ref); if(!car){++missing;continue;}
        int ia=-1,ib=-1;
        for(int k=0;k<a->cars;++k)if(a->carRef[k]==saved.recRef && a->carModel[k]==car->m_nModelIndex)ia=k;
        for(int k=0;k<b->cars;++k)if(b->carRef[k]==saved.recRef && b->carModel[k]==car->m_nModelIndex)ib=k;
        bool visible=ia>=0 && a->carVisible[ia];
        if(car->bIsVisible!=visible)++wrongVisibility;
        if(!visible)continue;
        ++shownCars; if(saved.standIn)++standins;
        float matrix[12]; ReplayRoot(a->car[ia],ib<0?nullptr:b->car[ib],w,static_cast<double>(b->tick-a->tick),matrix); compare(car,matrix);
    }
    for(const auto& saved:g_replay.savedPeds) {
        auto* p=CPools::GetPed(saved.ref); if(!p){++missing;continue;}
        const ReplayPed *pa=nullptr,*pb=nullptr;
        for(int k=0;k<a->npcs;++k)if(a->npc[k].ref==saved.recRef && a->npc[k].model==p->m_nModelIndex)pa=&a->npc[k];
        for(int k=0;k<b->npcs;++k)if(b->npc[k].ref==saved.recRef && b->npc[k].model==p->m_nModelIndex)pb=&b->npc[k];
        bool visible=pa && pa->visible;
        if(p->bIsVisible!=visible)++wrongVisibility;
        if(!visible)continue;
        ++shownPeds; if(saved.standIn)++standins;
        float matrix[12]; ReplayRoot(pa->matrix,pb?pb->matrix:nullptr,w,static_cast<double>(b->tick-a->tick),matrix); compare(p,matrix);
    }
    Log("Replay audit: tick %.3f cars %d peds %d standins %d position %.6f rw %.6f basis %.6f visibility %d missing %d",tick,shownCars,shownPeds,standins,maxPos,maxRw,maxBasis,wrongVisibility,missing);
    if(maxPos>0.002f || maxRw>0.002f || maxBasis>0.002f || wrongVisibility || missing)FinishTest("replay placement assertion failed");
}

// The Edit Clip panel's rows (Skate 3's "Edit Clip": the clip's camera and
// effects; the In / Out points and "Reset Timeline" from its timeline).
enum ClipRow { kRowCamera, kRowAim, kRowZoom, kRowSpeed, kRowEffect, kRowIn, kRowOut, kRowReset, kClipRows };

// The Edit Clip panel's controls: D-pad up/down a row, left/right its value, A sets.
void UpdateClipMenu(WORD pressed) {
    Replay& r = g_replay;
    ReplayClip& clip = CurrentClip();
    if (pressed & XINPUT_GAMEPAD_DPAD_DOWN) r.menuRow = (r.menuRow + 1) % kClipRows;
    if (pressed & XINPUT_GAMEPAD_DPAD_UP) r.menuRow = (r.menuRow + kClipRows - 1) % kClipRows;
    int step = (pressed & XINPUT_GAMEPAD_DPAD_RIGHT) ? 1 : (pressed & XINPUT_GAMEPAD_DPAD_LEFT) ? -1 : 0;
    bool set = (pressed & XINPUT_GAMEPAD_A) != 0;
    switch (r.menuRow) {
    case kRowCamera:
        if (step) LoadReplayCameras(clip.camera + step);
        break;
    case kRowAim:
        if (step) clip.body = (clip.body + step + 4) % 4;
        break;
    case kRowZoom:
        if (step) clip.zoom = std::fmin(1.6f, std::fmax(0.25f, clip.zoom * (step > 0 ? 1.f / 1.15f : 1.15f)));
        break;
    case kRowSpeed:
        if (step) {
            int i = 0;
            for (int k = 0; k < static_cast<int>(std::size(kClipSpeeds)); k++)
                if (std::fabs(kClipSpeeds[k] - clip.speed) < 0.01f) i = k;
            clip.speed = kClipSpeeds[std::clamp(i + step, 0, static_cast<int>(std::size(kClipSpeeds)) - 1)];
        }
        break;
    case kRowEffect:
        if (step) clip.effect = (clip.effect + step + kReplayEffects) % kReplayEffects;
        break;
    case kRowIn:
        if (set) {
            if (r.t < r.outPoint - kMarkerGap && MarkerFits(r.t, true, true)) r.inPoint = r.t, ReplayNote("In point set");
            else ReplayNote("Too close to another Marker or In/Out Point!");
        }
        break;
    case kRowOut:
        if (set) {
            if (r.t > r.inPoint + kMarkerGap && MarkerFits(r.t, true, true)) r.outPoint = r.t, ReplayNote("Out point set");
            else ReplayNote("Too close to another Marker or In/Out Point!");
        }
        break;
    case kRowReset:
        if (set) {
            ReplayClip keep = r.clips.front();
            r.markers.clear();
            r.clips.assign(1, keep);
            r.inPoint = 0.f, r.outPoint = static_cast<float>(r.span - 1);
            ReplayNote("Timeline reset");
        }
        break;
    }
}

// The replay's own smoke (GTA's "prt_smoke_huge" particles in a system of its
// own, so a rewind takes them away with the other effects): rocket trails.
FxSystem_c* ReplaySmoke(double now) {
    for (ReplayFx& f : g_replay.fx)
        if (f.slot == -2) return f.tick = static_cast<unsigned long long>(now), f.fx;
    RwV3d zero{0.f, 0.f, 0.f};
    FxSystem_c* fx = g_fxMan.CreateFxSystem(const_cast<char*>("prt_smoke_huge"), &zero, nullptr, true);
    if (!fx) return nullptr;
    fx->Play();
    g_replay.fx.push_back({fx, nullptr, -2, static_cast<unsigned long long>(now), true});
    return fx;
}

// His shots in a replay (option B part 1). GTA's tracers are put up for the
// replay's moment every frame (each fades by its age then, so paused,
// scrubbed or rewound they show as they were); played forward past a shot's
// tick, its muzzle smoke, impacts (sparks/dust, blood) and sounds are made
// again, and GTA's effects run on at the replay's pace (GTA's clock is held:
// they'd hang in the air), held while paused.
void ReplayShots(CPlayerPed* ped, float from, bool forward, float playedDt) {
    Replay& r = g_replay;
    double now = ReplayTick(), was = r.shotsAt; // (not `from`: frame steps, marker skips and test seeks move it before)
    (void)from;
    r.shotsAt = now;
    if (now < was || now - was >= 12.0) ReplayClearFx(), forward = false; // rewound or jumped: the effects made since aren't there (yet)
    TraceSlot* traces = GtaTraces();
    for (int k = 0; k < 16; k++) traces[k].exists = false;
    int slot = 0;
    unsigned clock = CTimer::m_snTimeInMilliseconds;
    bool played = false;
    for (const ReplayShot& s : r.shots) {
        if (!s.tick) continue;
        double age = (now - static_cast<double>(s.tick)) * g_replayPeriod * 1000.0; // ms
        if (s.kind == kShotTrace && age >= 0.0 && age < s.life && slot < 16) {
            TraceSlot& t = traces[slot++];
            t.start = s.a, t.end = s.b, t.radius = s.radius, t.alpha = s.alpha, t.life = s.life;
            t.created = clock - static_cast<uint32_t>(age);
            t.exists = true;
        }
        if (!forward || static_cast<double>(s.tick) <= was || static_cast<double>(s.tick) > now) continue;
        CVector a = s.a, b = s.b;
        if (s.kind == kShotGun) {
            if (s.smoke) g_fx.TriggerGunshot(ped, a, b, true);
            if (s.weapon == WEAPONTYPE_RLAUNCHER || s.weapon == WEAPONTYPE_RLAUNCHER_HS) {
                // A small puff just out of the launcher (GTA's own launch smoke
                // isn't recorded; the cloud is mostly the trail, below).
                if (FxSystem_c* smoke = ReplaySmoke(now)) {
                    CVector way = Normalised(b, CVector(1.f, 0.f, 0.f));
                    for (int k = 0; k < 2; k++) {
                        CVector at = a + way * (0.8f + 0.7f * k);
                        RwV3d pos{at.x, at.y, at.z}, vel{way.x * 0.5f, way.y * 0.5f, 0.2f};
                        FxPrtMult_c look(0.45f, 0.45f, 0.42f, 0.3f, 0.6f, 1.f, 1.f);
                        smoke->AddParticle(&pos, &vel, 0.f, &look, -1.f, 1.2f, 0.6f, 0);
                    }
                }
            }
            ped->m_weaponAudio.m_dwTimeLastFired = 0; // GTA plays a gunshot only 25 ms (its clock: held) after the last
            ped->m_weaponAudio.WeaponFire(static_cast<eWeaponType>(s.weapon), ped, 145); // AE_WEAPON_FIRE
            played = true;
        } else if (s.kind == kShotImpact) {
            if (s.blood) {
                if (CLocalisation::Blood()) g_fx.AddBlood(a, b, s.amount, s.light);
            } else {
                g_fx.AddBulletImpact(a, b, s.surface, s.amount, s.light);
            }
            if (s.angle >= 0.f) // CAudioEngine::ReportBulletHit
                reinterpret_cast<void(__thiscall*)(CAudioEngine*, CEntity*, int, const CVector&, float)>(0x506EC0)(&AudioEngine, nullptr, s.surface, a, s.angle);
            played = true;
        } else if (s.kind == kShotBoom) { // GTA's AddExplosion's effect and sound for its type (no damage, no fires)
            static const char* const kBoomFx[] = {"explosion_small", "explosion_molotov", "explosion_small", "explosion_small", "explosion_medium",
                                                  "explosion_medium", "explosion_large", "explosion_large", nullptr, nullptr,
                                                  "explosion_large", "explosion_small", "explosion_tiny"};
            const char* name = s.weapon >= 0 && s.weapon < static_cast<int>(std::size(kBoomFx)) ? kBoomFx[s.weapon] : "explosion_small";
            if (name) {
                RwV3d at{a.x, a.y, a.z};
                if (FxSystem_c* fx = g_fxMan.CreateFxSystem(const_cast<char*>(name), &at, nullptr, true)) {
                    fx->Play();
                    r.fx.push_back({fx, nullptr, -1, s.tick, true});
                }
            }
            if (s.smoke) // CAEExplosionAudioEntity::AddAudioEvent(AE_EXPLOSION) on CExplosion's own (0xC888D0)
                reinterpret_cast<void(__thiscall*)(void*, int, CVector&, float)>(0x4DCBE0)(reinterpret_cast<void*>(0xC888D0), 129, a,
                                                                                         s.weapon == 1 ? -36.f : 0.f);
            played = true;
        }
    }
    // Projectiles' trails (a rocket's smoke, a molotov's flame): GTA's own
    // effect from the projectile's blueprint, riding on the recorded spot,
    // made as the replay plays forward past its launch, stopped where the
    // projectile ended.
    // Fires the same way (key 100 + GTA's fire slot), on their recorded spots.
    if (forward) {
        const ReplayFrame *fa, *fb;
        float fw;
        if (ReplayFramesAt(now, fa, fb, fw)) {
            struct Rider { int key; void* look; float at[12]; };
            Rider riders[kReplayProjectiles + kReplayFires];
            int n = 0;
            for (int k = 0; k < fa->projectiles; k++) { // a rocket's smoke behind it as it flies (GTA's smoke particles)
                const ReplayProjectile& p = fa->projectile[k];
                if (p.weapon != WEAPONTYPE_ROCKET && p.weapon != WEAPONTYPE_ROCKET_HS) continue;
                FxSystem_c* smoke = ReplaySmoke(now);
                if (!smoke) break;
                const float* to = p.matrix;
                for (int j = 0; j < fb->projectiles; j++) if (fb->projectile[j].slot == p.slot) to = fb->projectile[j].matrix;
                float c[12];
                Lerp12(p.matrix, to, fw, c);
                CVector fwd(c[3], c[4], c[5]);
                RwV3d pos{c[9] - fwd.x * 0.5f, c[10] - fwd.y * 0.5f, c[11] - fwd.z * 0.5f}, vel{0.f, 0.f, 0.2f};
                FxPrtMult_c look(0.42f, 0.42f, 0.4f, 0.35f, 0.7f, 1.f, 1.4f);
                smoke->AddParticle(&pos, &vel, 0.f, &look, -1.f, 1.2f, 0.6f, 0);
            }
            for (int k = 0; k < fa->projectiles; k++) {
                const ReplayProjectile& p = fa->projectile[k];
                if (!p.trail) continue;
                const float* to = p.matrix;
                for (int j = 0; j < fb->projectiles; j++) if (fb->projectile[j].slot == p.slot) to = fb->projectile[j].matrix;
                riders[n].key = p.slot, riders[n].look = p.trail;
                Lerp12(p.matrix, to, fw, riders[n].at);
                n++;
            }
            for (int k = 0; k < fa->fires; k++) {
                const ReplayFire& fire = fa->fire[k];
                if (!fire.look) continue;
                const float m[12] = {1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, fire.pos.x, fire.pos.y, fire.pos.z};
                riders[n].key = 100 + fire.slot, riders[n].look = fire.look;
                std::copy(m, m + 12, riders[n].at);
                n++;
            }
            for (ReplayFx& f : r.fx) { // ended (the rocket burst, the fire went out): it stops making more
                if (f.slot < 0 || f.stopped) continue;
                if (std::none_of(riders, riders + n, [&](const Rider& x) { return x.key == f.slot; })) f.fx->Stop(), f.stopped = true;
            }
            for (int k = 0; k < n; k++) {
                ReplayFx* f = nullptr;
                for (ReplayFx& x : r.fx) if (x.slot == riders[k].key && !x.stopped) f = &x;
                if (!f) {
                    RwMatrix* follow = RwMatrixCreate();
                    if (!follow) continue;
                    ToRwMatrix(riders[k].at, follow);
                    RwV3d zero{0.f, 0.f, 0.f};
                    FxSystem_c* fx = g_fxMan.CreateFxSystem(static_cast<FxSystemBP_c*>(riders[k].look), &zero, follow, true);
                    if (!fx) {
                        RwMatrixDestroy(follow);
                        continue;
                    }
                    fx->Play();
                    r.fx.push_back({fx, follow, riders[k].key, fa->tick, false});
                    f = &r.fx.back();
                    if (g_test.enabled) Log("Replay: %s %d's effect made at %.2f s", riders[k].key >= 100 ? "fire" : "projectile", riders[k].key % 100,
                                            (now - r.first) * g_replayPeriod);
                }
                ToRwMatrix(riders[k].at, f->follow);
                f->tick = fa->tick; // (kept while it rides: a long fire isn't timed out)
            }
        }
    }
    // Effects older than 10 s of replay time are gone by now.
    for (size_t i = 0; i < r.fx.size();) {
        if (now - static_cast<double>(r.fx[i].tick) > 10.0 / g_replayPeriod) {
            g_fxMan.DestroyFxSystem(r.fx[i].fx);
            if (r.fx[i].follow) RwMatrixDestroy(r.fx[i].follow);
            r.fx.erase(r.fx.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            i++;
        }
    }
    if (played && g_test.enabled) Log("Replay: shots played at %.2f s", (now - r.first) * g_replayPeriod);
    static int shownBefore = -1;
    if (g_test.enabled && slot != shownBefore) Log("Replay: %d tracers shown at %.2f s", slot, (now - r.first) * g_replayPeriod);
    shownBefore = slot;
    if (forward && playedDt > 0.f && TheCamera.m_pRwCamera) g_fxMan.Update(TheCamera.m_pRwCamera, playedDt);
}

// Each frame a replay shows: Skate 3's controls, then the world at its moment.
void UpdateReplay(CPlayerPed* ped) {
    Replay& r = g_replay;
    ULONGLONG now = GetTickCount64();
    float dt = std::fmin(0.1f, static_cast<float>(now - r.lastMs) / 1000.f); // real time: GTA's clock is held
    r.lastMs = now;
    XINPUT_GAMEPAD p{};
    ReadAimPad(p);
    WORD pressed = p.wButtons & ~r.buttons;
    r.buttons = p.wButtons;
    float last = static_cast<float>(r.span - 1);
    if (r.menuOpen) { // Edit Clip: the D-pad and A are its; Y or B closes it
        if (pressed & (XINPUT_GAMEPAD_Y | XINPUT_GAMEPAD_B)) r.menuOpen = false;
        else UpdateClipMenu(pressed);
        pressed &= ~(XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT | XINPUT_GAMEPAD_A |
                     XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_Y);
    } else {
        if (pressed & XINPUT_GAMEPAD_B) {
            CloseReplay("B");
            return;
        }
        if (pressed & XINPUT_GAMEPAD_Y) r.menuOpen = true, r.playing = false, r.hidden = false;
        if (pressed & XINPUT_GAMEPAD_A) { // play / stop; from the In point when at the Out point
            r.playing = !r.playing;
            if (r.playing && (r.t >= r.outPoint - 0.5f || r.t < r.inPoint)) r.t = r.inPoint;
        }
        if (pressed & (XINPUT_GAMEPAD_DPAD_RIGHT | XINPUT_GAMEPAD_DPAD_LEFT)) LoadReplayCameras(CurrentClip().camera + ((pressed & XINPUT_GAMEPAD_DPAD_RIGHT) ? 1 : -1));
        if (pressed & XINPUT_GAMEPAD_X) PlaceOrDeleteMarker();
        if (pressed & XINPUT_GAMEPAD_RIGHT_THUMB) SkipToMarker(true);
        if (pressed & XINPUT_GAMEPAD_LEFT_THUMB) SkipToMarker(false);
        if (pressed & XINPUT_GAMEPAD_BACK) r.hidden = !r.hidden; // Skate 3's HIDE
    }
    {   // The clip's camera, its own controls (Skate 3's camera placement: "Pan
        // camera" left stick, "Rotate camera" right stick, "Elevate camera"
        // D-pad up/down; its zoom is in Edit Clip here).
        auto axis = [](SHORT v) {
            float f = v / 32767.f;
            return std::fabs(f) < 0.2f ? 0.f : (f - std::copysign(0.2f, f)) / 0.8f;
        };
        float lx = axis(p.sThumbLX), ly = axis(p.sThumbLY), rx = axis(p.sThumbRX), ry = axis(p.sThumbRY);
        float rise = r.menuOpen ? 0.f : (p.wButtons & XINPUT_GAMEPAD_DPAD_UP) ? 1.f : (p.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) ? -1.f : 0.f;
        ReplayClip& clip = CurrentClip();
        const CVector up(0.f, 0.f, 1.f);
        if (clip.camera == kCamFollow) { // round him, nearer / farther, higher / lower
            ReplayOwnCam& c = clip.follow;
            c.yaw = WrapPi(c.yaw - lx * 1.6f * dt);
            c.dist = std::fmin(std::fmax(c.dist * (1.f - ly * 0.9f * dt), 1.2f), 15.f);
            c.pitch = std::fmin(std::fmax(c.pitch + (ry + rise) * 0.9f * dt, -0.3f), 1.45f);
        } else if (clip.camera == kCamTripod || clip.camera == kCamFree) { // moved along the ground the way it looks, up / down; Free looks round
            ReplayOwnCam& c = clip.camera == kCamTripod ? clip.tripod : clip.freeCam;
            CVector look = r.haveShown ? r.shown.fwd : CVector(std::cos(c.yaw), std::sin(c.yaw), 0.f);
            CVector ahead = Normalised(CVector(look.x, look.y, 0.f), CVector(0.f, 1.f, 0.f)), right = Cross(ahead, up);
            if (!c.placed && r.haveShown) c.pos = r.shown.pos, c.placed = true;
            c.pos = c.pos + (right * lx + ahead * ly) * (5.f * dt) + up * (rise * 2.5f * dt);
            if (clip.camera == kCamFree) {
                c.yaw = WrapPi(c.yaw - rx * 1.6f * dt);
                c.pitch = std::fmin(std::fmax(c.pitch + ry * 1.2f * dt, -1.45f), 1.45f);
            }
        }
    }
    if (pressed & XINPUT_GAMEPAD_RIGHT_SHOULDER) r.t += 1.f, r.playing = false;
    if (pressed & XINPUT_GAMEPAD_LEFT_SHOULDER) r.t -= 1.f, r.playing = false;
    // The triggers scrub (Skate 3: ManualReplayForwardFrame = RTrigger, ...Reverse... = LTrigger), faster the harder.
    float rt = p.bRightTrigger / 255.f, lt = p.bLeftTrigger / 255.f;
    bool scrubbing = rt > 0.08f || lt > 0.08f;
    if (!r.test) r.speed = rt > 0.08f ? 0.1f + 1.9f * rt : lt > 0.08f ? -(0.1f + 1.9f * lt) : r.playing ? 1.f : 0.f;
    // Played (not scrubbed): at the clip's speed, and the moments GTA's clock
    // was slowed (Hall of Meat's slow motion) slowed as they were.
    float speed = r.speed, from = r.t;
    const ReplayFrame *fa, *fb;
    float fw;
    if (r.playing && !scrubbing && !r.test) {
        speed *= CurrentClip().speed;
        if (ReplayFramesAt(ReplayTick(), fa, fb, fw)) speed *= std::fmin(1.f, std::fmax(0.1f, fa->timeScale + (fb->timeScale - fa->timeScale) * fw));
    }
    r.t = std::fmin(std::fmax(r.t + speed * dt / g_replayPeriod, 0.f), last);
    if (r.playing && r.t >= r.outPoint) r.t = r.outPoint, r.playing = false; // plays In to Out
    if (r.t >= last && r.speed > 0.f) r.playing = false;
    ReplayPlaceWorld(ped);
    // Its skate sounds, played forward (paused, rewound or jumped: quiet, and
    // no pops or landings fired by the counters jumping).
    bool forward = r.t > from && r.t - from < 12.f;
    if (forward && ReplayFramesAt(ReplayTick(), fa, fb, fw) && fa->haveFeedback) {
        CVector feet(fa->ped[9], fa->ped[10], fa->ped[11] - g_cfg.feetOffset);
        UpdateSounds(dt * std::fabs(speed), fa->feedback, &feet, &fa->push);
        r.soundsOn = true;
    } else if (r.soundsOn) {
        SilenceSounds();
        r.soundsOn = false;
    }
    ReplayShots(ped, from, forward, forward ? dt * std::fabs(speed) : 0.f);
}

// Hall of Meat's X-ray where the replay's moment had it: Skate 3's bones on
// the pose replayed, coloured by that moment's hits (DrawReplay, under its screen).
void DrawReplayXray() {
    const ReplayFrame *a, *b;
    float w;
    if (!ReplayFramesAt(ReplayTick(), a, b, w) || a->xrayMs < 0) return; // (-1 once the bail ended)
    float fade = std::fmin(1.f, a->xrayMs / 1000.f / 0.15f);
    float live[kHomCount];
    std::copy(g_hom.worst, g_hom.worst + kHomCount, live);
    std::copy(a->worst, a->worst + kHomCount, g_hom.worst);
    bool posed = g_hom.posed;
    g_hom.posed = true;
    bool drawn = DrawXrayBones(fade);
    g_hom.posed = posed;
    static unsigned frames = 0;
    if (g_test.enabled && ++frames % 20 == 1) {
        int broken = 0, hit = 0;
        for (int k = 0; k < kHomCount; k++) broken += a->worst[k] >= kHomBreak, hit += a->worst[k] >= kHomHit && a->worst[k] < kHomBreak;
        Log("Test: replay X-ray at tick %llu (%d ms in, fade %.2f): %d broken, %d hard hits, %s", a->tick, a->xrayMs, fade, broken, hit,
            drawn ? "drawn" : "NOT drawn");
    }
    std::copy(live, live + kHomCount, g_hom.worst);
}

// Tests (`replay marker|in|out|menu|hide|next|previous|clipspeed X`): as the
// pad would; logs the timeline after.
void ReplayTestCommand(const std::string& name, float value) {
    Replay& r = g_replay;
    if (name == "marker") PlaceOrDeleteMarker();
    else if (name == "in" || name == "out") r.menuRow = name == "in" ? kRowIn : kRowOut, UpdateClipMenu(XINPUT_GAMEPAD_A);
    else if (name == "menu") r.menuOpen = !r.menuOpen;
    else if (name == "hide") r.hidden = !r.hidden;
    else if (name == "next" || name == "previous") SkipToMarker(name == "next");
    else if (name == "clipspeed") CurrentClip().speed = value;
    else if (name == "clipeffect") CurrentClip().effect = std::clamp(static_cast<int>(value), 0, kReplayEffects - 1);
    std::string marks;
    for (float m : r.markers) marks += " " + std::to_string(m * g_replayPeriod).substr(0, 5);
    Log("Test: replay timeline: %zu clips (markers at%s s), In %.2f s, Out %.2f s; at %.2f s in clip %zu (camera %d, speed %.2f)", r.clips.size(),
        marks.empty() ? " none" : marks.c_str(), r.inPoint * g_replayPeriod, r.outPoint * g_replayPeriod, r.t * g_replayPeriod, ClipIndexAt(r.t) + 1,
        CurrentClip().camera, CurrentClip().speed);
}

int ReplayCameraNow() {
    return g_replay.clips.empty() ? -1 : CurrentClip().camera;
}

// A film timecode: m:ss.t
std::string Timecode(float seconds) {
    char s[24];
    int m = static_cast<int>(seconds / 60.f);
    snprintf(s, sizeof s, "%d:%04.1f", m, seconds - m * 60.f);
    return s;
}

// The replay's screen (Skate 3's Instant Replay Mode): the Timeline along the
// top, a film one: a ruler (a tick every second, a timecode every 5), the
// clips between their Clip Markers (the one the cursor is in lit, each
// numbered), the In / Out brackets and the cursor; above it the clip, its
// camera and what's playing; the Edit Clip panel; the controls along the
// bottom. The mod's green. BACK hides it all (Skate 3's HIDE).
void DrawReplay() {
    const Replay& r = g_replay;
    if (!r.active || FrontEndMenuManager.m_bMenuActive || r.clips.empty()) return;
    const ReplayClip& clip = ClipAt(r.t);
    if (g_test.enabled) { // tests: where GTA's camera really is and where CJ is on screen, the first frames after a camera change
        static int lastCamera = -1, frames = 0;
        frames = clip.camera == lastCamera ? frames + 1 : 0;
        lastCamera = clip.camera;
        CPlayerPed* p = FindPlayerPed(-1);
        if (frames == 3 && p) {
            RwV3d in{p->GetPosition().x, p->GetPosition().y, p->GetPosition().z}, out{};
            float sw = 0.f, sh = 0.f;
            bool on = CSprite::CalcScreenCoors(in, &out, &sw, &sh, false);
            CVector cam = TheCamera.GetPosition();
            Log("Test:   GTA's camera at %.2f %.2f %.2f (mode %d); CJ at %.2f %.2f %.2f %s screen %.0f %.0f (depth %.1f)", cam.x, cam.y, cam.z,
                TheCamera.m_aCams[TheCamera.m_nActiveCam].m_nMode, in.x, in.y, in.z, on ? "on" : "OFF", out.x, out.y, out.z);
        }
    }
    DrawReplayXray(); // under its screen, as Hall of Meat's is under the HUD
    DrawReplayEffect(clip.effect); // the clip's effect over the picture (not over its screen)
    if (r.hidden) return;
    float W = SCREEN_WIDTH, H = SCREEN_HEIGHT, u = H / 448.f, ks = 1.f / buttons::HudTextScale();
    const CRGBA white(255, 255, 255, 240), dim(170, 190, 175, 230);
    const float last = static_cast<float>(std::max<uint32_t>(r.span, 2) - 1);
    const float x0 = 40.f * u, x1 = W - 40.f * u, by = 30.f * u, bh = 9.f * u; // the timeline's bar
    auto X = [&](float tick) { return x0 + (x1 - x0) * std::fmin(1.f, std::fmax(0.f, tick / last)); };
    Box(x0 - 8.f * u, 8.f * u, x1 + 8.f * u, by + bh + 22.f * u, CRGBA(6, 20, 9, 200));
    Box(x0 - 8.f * u, 8.f * u, x1 + 8.f * u, 9.f * u, kGroveDark);
    // The clips: shaded in turn, the cursor's lit, numbered when there's room; outside In..Out darker.
    size_t current = ClipIndexAt(r.t);
    for (size_t i = 0; i < r.clips.size(); i++) {
        float a = i == 0 ? 0.f : r.markers[i - 1], b = i + 1 < r.clips.size() ? r.markers[i] : last;
        CRGBA shade = i == current ? CRGBA(kGrove.r, kGrove.g, kGrove.b, 120) : i % 2 ? CRGBA(255, 255, 255, 36) : CRGBA(255, 255, 255, 22);
        Box(X(a), by, X(b), by + bh, shade);
        if (r.clips.size() > 1 && X(b) - X(a) > 14.f * u) Text((X(a) + X(b)) * 0.5f, by + 1.f * u, 0.32f, std::to_string(i + 1), i == current ? white : dim, ALIGN_CENTER, FONT_MENU, u);
    }
    Box(x0, by, X(r.inPoint), by + bh, CRGBA(0, 0, 0, 120)); // before In, after Out
    Box(X(r.outPoint), by, x1, by + bh, CRGBA(0, 0, 0, 120));
    Box(x0, by + bh - 1.5f * u, X(r.t), by + bh, kGrove); // played so far
    // The ruler under it: a tick a second, taller with a timecode every 5.
    float seconds = last * g_replayPeriod;
    for (int s = 0; s <= static_cast<int>(seconds); s++) {
        float tx = X(s / g_replayPeriod), tall = s % 5 == 0 ? 6.f : 3.f;
        Box(tx - 0.5f * u, by + bh + 1.f * u, tx + 0.5f * u, by + bh + (1.f + tall) * u, s % 5 == 0 ? white : dim);
        if (s % 5 == 0) Text(tx, by + bh + 8.f * u, 0.3f, Timecode(static_cast<float>(s)).substr(0, Timecode(static_cast<float>(s)).size() - 2), dim, ALIGN_CENTER, FONT_MENU, u);
    }
    // The Clip Markers, the In / Out brackets, the cursor.
    for (float m : r.markers) Box(X(m) - 1.f * u, by - 3.f * u, X(m) + 1.f * u, by + bh + 3.f * u, white);
    for (int k = 0; k < 2; k++) {
        float bx = X(k ? r.outPoint : r.inPoint), dir = k ? -1.f : 1.f;
        Box(bx - 1.f * u, by - 4.f * u, bx + 1.f * u, by + bh + 4.f * u, kGrove);
        Box(std::fmin(bx, bx + dir * 4.f * u), by - 4.f * u, std::fmax(bx, bx + dir * 4.f * u), by - 2.5f * u, kGrove);
        Box(std::fmin(bx, bx + dir * 4.f * u), by + bh + 2.5f * u, std::fmax(bx, bx + dir * 4.f * u), by + bh + 4.f * u, kGrove);
    }
    float cx = X(r.t);
    Box(cx - 1.5f * u, by - 6.f * u, cx + 1.5f * u, by + bh + 6.f * u, CRGBA(255, 220, 90, 255));
    // Above it: the clip and its camera; what's playing and where.
    std::string name = "CLIP " + std::to_string(current + 1) + "/" + std::to_string(r.clips.size()) + "   " + kReplayCameraNames[clip.camera];
    if (clip.camera == kCamFollow || clip.camera == kCamTripod) name += std::string(" - ") + kReplayBodyNames[clip.body];
    if (r.tooFar) name += " (too far: Game Camera)";
    char extra[48] = "";
    if (std::fabs(clip.zoom - 1.f) > 0.02f || std::fabs(clip.speed - 1.f) > 0.01f) snprintf(extra, sizeof extra, "   ZOOM x%.1f   SPEED x%.2g", 1.f / clip.zoom, clip.speed);
    name += extra;
    if (clip.effect) name += std::string("   ") + kReplayEffectNames[clip.effect];
    for (char& ch : name) ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
    Text(x0, 13.f * u, 0.6f, name, kGrove, ALIGN_LEFT, FONT_MENU, u);
    const char* doing = r.speed > 1.05f ? "FORWARD" : r.speed > 0.f ? (r.speed < 0.95f ? "SLOW" : "PLAYING") : r.speed < 0.f ? "REWIND" : "PAUSED";
    std::string status = std::string(doing) + "   " + Timecode(r.t * g_replayPeriod) + " / " + Timecode(last * g_replayPeriod);
    Text(x1, 13.f * u, 0.6f, status, white, ALIGN_RIGHT, FONT_MENU, u);
    CFont::DrawFonts();
    if (GetTickCount64() < r.noteUntil) { // a short message under the timeline
        float wide = 0.f;
        buttons::Rich(r.note, 0.f, 0.f, 0.7f * ks, u, white, W, false, &wide);
        Box((W - wide) * 0.5f - 8.f * u, by + bh + 26.f * u, (W + wide) * 0.5f + 8.f * u, by + bh + 42.f * u, CRGBA(6, 20, 9, 200));
        buttons::Rich(r.note, (W - wide) * 0.5f, by + bh + 29.f * u, 0.7f * ks, u, white, W, true);
        CFont::DrawFonts();
    }
    if (r.menuOpen) { // Edit Clip
        const char* labels[kClipRows] = {"Camera", "Aim At", "Zoom", "Speed", "Effect", "In Point", "Out Point", "Reset Timeline"};
        char zoom[16], speed[16];
        snprintf(zoom, sizeof zoom, "x%.1f", 1.f / clip.zoom);
        snprintf(speed, sizeof speed, "x%.2g", clip.speed);
        bool aims = clip.camera == kCamFollow || clip.camera == kCamTripod;
        std::string values[kClipRows] = {kReplayCameraNames[clip.camera], aims ? kReplayBodyNames[clip.body] : "-", zoom, speed, kReplayEffectNames[clip.effect],
                                         Timecode(r.inPoint * g_replayPeriod) + "   {A} Here", Timecode(r.outPoint * g_replayPeriod) + "   {A} Here", "{A}"};
        float px = 18.f * u, py = 90.f * u, pw = 210.f * u, row = 15.f * u;
        Box(px, py, px + pw, py + 22.f * u + row * static_cast<float>(kClipRows), CRGBA(6, 20, 9, 215));
        Box(px, py, px + pw, py + 1.f * u, kGroveDark);
        Text(px + 8.f * u, py + 5.f * u, 0.7f, "EDIT CLIP " + std::to_string(current + 1), kGrove, ALIGN_LEFT, FONT_MENU, u);
        for (int k = 0; k < kClipRows; k++) {
            float ry = py + 22.f * u + row * k;
            bool on = k == r.menuRow;
            if (on) Box(px + 4.f * u, ry - 1.f * u, px + pw - 4.f * u, ry + row - 2.f * u, CRGBA(kGrove.r, kGrove.g, kGrove.b, 70));
            Text(px + 10.f * u, ry + 1.f * u, 0.55f, labels[k], on ? white : dim, ALIGN_LEFT, FONT_SUBTITLES, u);
            std::string v = on && k <= kRowEffect ? "< " + values[k] + " >" : values[k];
            buttons::Rich(v, px + 92.f * u, ry, 0.55f * ks, u, on ? white : dim, pw - 96.f * u, true);
        }
        CFont::DrawFonts();
    }
    // The controls along the bottom, grouped (user 2026-10-12: face buttons
    // next to each other, buttons kept in groups as Skate 3's own help has
    // them: Playback, Markers, Cameras): the bottom row is the face buttons
    // (Skate 3's bar: Play/Stop, Place/Delete Marker, Edit Clip, Exit), the
    // row above Playback | Markers | Camera | Hide, each group its own box;
    // above that, the clip's camera's own controls.
    std::vector<std::vector<std::string>> rows(3);
    if (r.menuOpen) {
        rows[0] = {"{UP} {DOWN} Choose      {LEFT} {RIGHT} Change", "{A} Set      {Y} {B} Done"};
    } else {
        rows[0] = {"{A} Play / Stop      {X} Place / Delete Marker      {Y} Edit Clip      {B} Exit"};
        rows[1] = {"{LT} {RT} Rewind / Forward      {LB} {RB} Frame", "{L3} {R3} Previous / Next Marker", "{LEFT} {RIGHT} Camera", "{BACK} Hide"};
    }
    std::string own;
    if (clip.camera == kCamFollow) own = "{LS} Round Him / Nearer      {RS} {UP} {DOWN} Higher / Lower";
    else if (clip.camera == kCamTripod) own = "{LS} Move      {UP} {DOWN} Raise / Lower";
    else if (clip.camera == kCamFree) own = "{LS} Move      {RS} Look      {UP} {DOWN} Raise / Lower";
    if (r.menuOpen && !own.empty()) own = own.substr(0, own.find("      {UP}")); // the D-pad is the panel's then
    if (!own.empty()) rows[2] = {own};
    const float gap = 8.f * u, pad = 8.f * u, scale = 0.6f * ks;
    float hy = H - 28.f * u;
    for (const auto& row : rows) {
        if (row.empty()) continue;
        std::vector<float> widths;
        float total = 0.f;
        for (const std::string& group : row) {
            float wide = 0.f;
            buttons::Rich(TitleCase(group), 0.f, 0.f, scale, u, white, W, false, &wide);
            widths.push_back(wide);
            total += wide + 2.f * pad;
        }
        total += gap * static_cast<float>(row.size() - 1);
        float hx = (W - total) * 0.5f;
        for (size_t g = 0; g < row.size(); g++) {
            Box(hx, hy - 4.f * u, hx + widths[g] + 2.f * pad, hy + 14.f * u, CRGBA(6, 20, 9, 190));
            Box(hx, hy - 4.f * u, hx + widths[g] + 2.f * pad, hy - 3.f * u, kGroveDark); // a thin green edge on top of each group
            buttons::Rich(TitleCase(row[g]), hx + pad, hy, scale, u, white, W, true);
            hx += widths[g] + 2.f * pad + gap;
        }
        CFont::DrawFonts();
        hy -= 20.f * u;
    }
}

// ------------------------------------------------ placed objects in saves
// SAVE PLACED OBJECTS (Options > SAN ANSKATEAS; user 2026-10-13, Disabled
// by default): with it on, placed objects stay wherever CJ goes, and each GTA
// save writes them to a file of ours beside it (GTASAsf1.b ->
// GTASAsf1.b.SanAnskateas-objects.txt); loading that save puts them back.
// A save made with it off (or with nothing placed) deletes that file; one
// whose save file changed after it was written (saved over by a game without
// the mod, a save copied in) is ignored. GTA's own save never holds them,
// setting or not (Dropper::HideForSave).
constexpr uintptr_t kSaveSlotCall = 0x578DFA;    // the menu -> C_PcSave::SaveSlot(slot) (thiscall on s_PcSaveHelper 0xC17034)
constexpr uintptr_t kGenericLoadCall = 0x53C70B; // CGame::InitialiseWhenRestarting -> CGenericGameStorage::GenericLoad(bool&)
constexpr uintptr_t kSaveFileName = 0xC16DB8;    // CGenericGameStorage::ms_SaveFileName (set by SaveSlot)
constexpr uintptr_t kLoadFileName = 0xC15FC8;    // CGenericGameStorage::ms_LoadFileName (the save being loaded)
uintptr_t g_saveSlotPrev = 0, g_genericLoadPrev = 0;
// Saves made before HideForSave (v1.1 and the 1.2 builds before 2026-10-13)
// hold our objects in GTA's own object list, by model number. In a game just
// started our models don't exist yet, and GTA's loader made a CObject of an
// empty model slot: the game crashed loading that save (test 2026-10-13,
// tests/save-objects-c.txt). Its CObject(model, false) call is hooked: an
// empty slot gets a stand-in model and the object goes once the load ends.
constexpr uintptr_t kLoadedObjectCall = 0x5D4AEC; // CPools::LoadObjectPool -> CObject::CObject(int model, bool)
uintptr_t g_loadedObjectPrev = 0;
std::vector<CObject*> g_loadStrays;

int StandInModel() {
    static int found = -1;
    for (int id = 1000; found < 0 && id < 20000; id++) {
        CBaseModelInfo* mi = CModelInfo::GetModelInfo(id);
        if (mi && mi->GetModelType() == MODEL_INFO_ATOMIC) found = id;
    }
    return found;
}

void* __fastcall LoadedObjectHook(void* self, void*, int model, bool create) {
    int use = model;
    if (model >= 0 && model < 20000 && !CModelInfo::GetModelInfo(model) && StandInModel() >= 0) use = StandInModel();
    void* o = reinterpret_cast<void*(__thiscall*)(void*, int, bool)>(g_loadedObjectPrev)(self, use, create);
    if (use != model && o) g_loadStrays.push_back(static_cast<CObject*>(o));
    return o;
}

struct SavedObjectsLoad {
    bool pending = false; // a loaded save's objects wait for the dropper (the engine loads in the background)
    std::string text;
    std::wstring from;
} g_savedLoad;

std::wstring SaveFilePath(uintptr_t name) {
    const char* s = reinterpret_cast<const char*>(name);
    char full[MAX_PATH];
    if (!s[0] || !GetFullPathNameA(s, MAX_PATH, full, nullptr)) return L"";
    wchar_t wide[MAX_PATH];
    return MultiByteToWideChar(CP_ACP, 0, full, -1, wide, MAX_PATH) ? std::wstring(wide) : L"";
}

std::wstring SavedObjectsFile(const std::wstring& save) { return save + L".SanAnskateas-objects.txt"; }

// The save file's size and last write, so a save replaced since isn't given
// the objects of the one it replaced.
std::string SaveStamp(const std::wstring& save) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (!GetFileAttributesExW(save.c_str(), GetFileExInfoStandard, &a)) return "";
    char out[64];
    snprintf(out, sizeof out, "%lu %lu %lu", a.nFileSizeLow, a.ftLastWriteTime.dwHighDateTime, a.ftLastWriteTime.dwLowDateTime);
    return out;
}

constexpr const char* kSavedObjectsHeader = "# SanAnskateas placed objects 1, save ";

void WriteSavedObjects(const std::wstring& save) {
    std::wstring file = SavedObjectsFile(save);
    if (!g_cfg.saveObjects || g_dropper.placed.empty()) {
        if (DeleteFileW(file.c_str())) Log("Dropper: the save has no placed objects (%s): its objects file deleted", g_cfg.saveObjects ? "none placed" : "setting off");
        return;
    }
    std::string text = std::string(kSavedObjectsHeader) + SaveStamp(save) + "\n" + g_dropper.Saved();
    std::ofstream f(file, std::ios::binary | std::ios::trunc);
    f << text;
    f.close();
    if (f) Log("Dropper: %zu placed objects saved with %s", g_dropper.placed.size(), Utf8(save).c_str());
    else Log("Dropper: couldn't write %s", Utf8(file).c_str());
}

void ReadSavedObjects(const std::wstring& save) {
    g_savedLoad = {};
    std::wstring file = SavedObjectsFile(save);
    std::ifstream f(file, std::ios::binary);
    if (!f) return; // none kept with this save
    std::string text((std::istreambuf_iterator<char>(f)), {});
    std::string first = text.substr(0, text.find('\n'));
    if (!first.empty() && first.back() == '\r') first.pop_back();
    if (first.rfind(kSavedObjectsHeader, 0) != 0 || first.substr(strlen(kSavedObjectsHeader)) != SaveStamp(save)) {
        Log("Dropper: %s isn't from this save (it was saved over since): not used", Utf8(file).c_str());
        return;
    }
    if (!g_cfg.saveObjects) {
        Log("Dropper: the save has placed objects, not put back (SAVE PLACED OBJECTS is off)");
        return;
    }
    g_savedLoad.pending = true, g_savedLoad.text = text, g_savedLoad.from = save;
}

// While GTA saves: our objects out of its world (its save would keep them),
// back after; then our file beside the save.
uint32_t __fastcall SaveSlotHook(void* helper, void*, int slot) {
    g_dropper.HideForSave();
    uint32_t result = reinterpret_cast<uint32_t(__thiscall*)(void*, int)>(g_saveSlotPrev)(helper, slot);
    g_dropper.ShowAfterSave(g_api);
    if ((result & 0xFF) == 0) { // GTA's "saved" (it reads only the low byte)
        std::wstring save = SaveFilePath(kSaveFileName);
        if (!save.empty()) WriteSavedObjects(save);
    }
    return result;
}

bool __cdecl GenericLoadHook(bool* variablesLoaded) {
    g_loadStrays.clear();
    bool ok = reinterpret_cast<bool(__cdecl*)(bool*)>(g_genericLoadPrev)(variablesLoaded);
    if (ok) { // (a failed load: GTA clears the world itself)
        for (CObject* o : g_loadStrays) {
            CWorld::Remove(o);
            delete o;
        }
        if (!g_loadStrays.empty()) Log("Dropper: GTA's save held %zu objects whose models don't exist (placed with an older version): removed", g_loadStrays.size());
    }
    g_loadStrays.clear();
    g_savedLoad = {};
    if (ok) {
        std::wstring save = SaveFilePath(kLoadFileName);
        if (!save.empty()) ReadSavedObjects(save);
    }
    return ok;
}

// Tests: a save into slot (1-8) as the menu makes it; raw = GTA's own alone.
uint32_t TestSaveGame(int slot, bool raw) {
    void* helper = reinterpret_cast<void*>(0xC17034); // s_PcSaveHelper
    if (raw) return reinterpret_cast<uint32_t(__thiscall*)(void*, int)>(0x619060)(helper, slot - 1);
    if (!g_saveSlotPrev) return 2;
    return SaveSlotHook(helper, nullptr, slot - 1);
}

void HookSaves() {
    g_saveSlotPrev = settings_menu::CallTarget(kSaveSlotCall);
    g_genericLoadPrev = settings_menu::CallTarget(kGenericLoadCall);
    g_loadedObjectPrev = settings_menu::CallTarget(kLoadedObjectCall);
    if (!g_saveSlotPrev || !g_genericLoadPrev || !g_loadedObjectPrev) {
        g_saveSlotPrev = g_genericLoadPrev = g_loadedObjectPrev = 0;
        Log("Dropper: GTA's save/load calls aren't where expected: placed objects can't be saved");
        return;
    }
    settings_menu::WriteCall(kSaveSlotCall, reinterpret_cast<const void*>(&SaveSlotHook));
    settings_menu::WriteCall(kGenericLoadCall, reinterpret_cast<const void*>(&GenericLoadHook));
    settings_menu::WriteCall(kLoadedObjectCall, reinterpret_cast<const void*>(&LoadedObjectHook));
}

// A loaded save's objects, once the dropper can make them.
void RestoreSavedObjects(CPlayerPed* ped) {
    if (!g_savedLoad.pending || !ped || !g_dropper.Ready()) return;
    g_savedLoad.pending = false;
    int n = g_dropper.Restore(g_api, g_savedLoad.text);
    Log("Dropper: %d placed objects put back from %s (%zu placed now)", n, Utf8(g_savedLoad.from).c_str(), g_dropper.placed.size());
    g_savedLoad.text.clear();
}

#include "customization_menu.h"

void OnFrame() {
    g_perf.Frame(g_skate.active);
    CPlayerPed* ped = FindPlayerPed(-1);
    UpdateAudioMix();
    bool key = ToggleKeyPressed();
    if (key && (GetAsyncKeyState(VK_CONTROL) & 0x8000)) { // Ctrl + J: restart the engine instead
        RestartEngine();
        key = false;
    }
    bool combo = false;
    if (g_cfg.padToggle) combo = g_sticks.Update(ped, g_skate.active, g_cfg.comboWindowMs);
    bool toggle = (key || combo) && !g_drop.open; // the dropper uses L3 and R3 itself
    UpdateButtonLook(false);
    SyncGInputButtons();
    if (g_test.enabled) TestFrame(ped);
    Load load = g_load.load(std::memory_order_acquire);

    if (load == Load::Ready && !g_readyAnnounced && ped) {
        g_readyAnnounced = true;
        Message("Skate 3 is ready. Press " + ToggleKeyIcon() + " or {L3} + {R3} to skate.");
    }
    g_dropper.SyncSession(g_api, load == Load::Ready ? g_session : nullptr);
    RestoreSavedObjects(ped);
    if (ped) {
        CVehicle* driven = ped->bInVehicle && ped->m_pVehicle && ped->m_pVehicle->m_pDriver == ped ? ped->m_pVehicle : nullptr;
        g_dropper.Update(g_api, ped->GetPosition(), !g_skate.active && !ped->bInVehicle, driven);
    }
    g_drop.test = g_test.enabled;
    if (UpdateCustomization(ped, load == Load::Ready)) {
        BlockPlayerPad();
        if (g_skate.active) {
            AdvanceGesturePreview();
            PlaceCJ(ped);
            SilenceSounds();
        }
        return;
    }
    UpdateDropMenu(ped, load == Load::Ready);
    if (g_drop.open) BlockPlayerPad(); // on foot: CJ holds still while it's open

    if (g_skate.active) {
        if (ped != g_skate.ped) {
            Stop("the player changed", false); // the old ped may be gone
        } else if (g_replay.active) { // a replay shows: the engine and GTA's world hold still (UpdateReplay plays its sounds)
            BlockPlayerPad();
            UpdateReplay(ped);
        } else if (Blocked b = Blocker(ped); b.why) {
            Stop(b.why, true, b.momentum ? Exit::Momentum : Exit::Freeze);
        } else if ((ped->GetPosition() - g_skate.placed).Magnitude() > 2.f) {
            Stop("the game moved the player", true);
        } else {
            BlockPlayerPad();
            float dt = CTimer::ms_fTimeStep / 50.f; // time step is in 50 fps frames
            {   // BACK opens the replay (user 2026-10-12; the pause menu does too)
                XINPUT_GAMEPAD pad{};
                bool back = !g_drop.open && ReadAimPad(pad) && (pad.wButtons & XINPUT_GAMEPAD_BACK);
                if (back && (pad.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER)) g_replay.backHeld = true;
                if (back && !g_replay.backHeld) OpenReplay();
                g_replay.backHeld = back;
                if (g_replay.active) return;
            }
            g_perf.Time(Perf::Aim, [&] {
                UpdateSkitch(dt);   // before aiming: RB on a bumper in reach grabs it
                UpdateAim(ped, dt); // before the step: it decides what the engine sees of the pad
            });
            int steps = 0;
            // The engine steps on its own thread while GTA's frame goes on:
            // this takes the step started last frame and starts the next
            // (low-end PCs sat at ~50 fps while GTA waited for each step).
            g_perf.Time(Perf::Engine, [&] {
                steps = g_drop.open ? 0 : g_test.enabled ? TestStep() : g_api.update_async(g_session, dt); // paused while the dropper is open
            });
            g_perf.steps += std::max(steps, 0);
            ObserveNativeGesture();
            bool failed = !Check(steps, "sk_update") || (!g_drop.open && !Check(g_api.get_pose(g_session, &g_skate.pose), "sk_get_pose"));
            if (!failed) ObserveNativeGesture();
            char note[600]; // the engine's own notes (a NaN guard tripped, and on what)
            while (g_api.take_note(note, sizeof note) > 0) Log("Skate engine: %s", note);
            if (failed && RecoverEngine(ped)) failed = false;
            if (failed) {
                Stop("the Skate engine reported an error", true);
                Message("Skate stopped after an engine error (see SanAnskateas.log).");
            } else {
                PlaceCJ(ped);
                g_perf.Time(Perf::World, [] { StreamWorld(); });
                g_perf.Time(Perf::Cars, [] { CheckCarHits(); });
                LogStats(ped);
                if (g_test.enabled) { // every state change, with where and how fast (grinds, bails)
                    static std::string last;
                    std::string state = g_api.state(g_session);
                    if (state != last) {
                        const SkPose& p = g_skate.pose;
                        Log("Test: state %s at %.2f %.2f %.2f, %.2f m/s", state.c_str(), p.root[12], p.root[13], p.root[14],
                            std::sqrt(p.velocity[0] * p.velocity[0] + p.velocity[1] * p.velocity[1] + p.velocity[2] * p.velocity[2]));
                        last = state;
                    }
                }
                CheckPad();
                SkFeedback feedback{};
                if (g_drop.open) {
                    SilenceSounds(); // he's paused
                } else {
                    g_perf.Time(Perf::Feedback, [&] {
                        if (g_api.feedback(g_session, &feedback) == 0) {
                            UpdateSounds(dt, feedback);
                            UpdateHud(dt, feedback);
                            LogBail(feedback);
                        }
                        UpdateRadio();
                    });
                }
                // Skate has no water: below the surface, CJ swims instead.
                const float* r = g_skate.pose.root;
                float water = 0.f;
                if (CWaterLevel::GetWaterLevel(r[12], r[13], r[14], &water, false, nullptr) && r[14] < water - 0.4f) {
                    Stop("rode into water", true, Exit::Momentum);
                }
            }
        }
        if (toggle && g_skate.active) {
            Stop(combo ? "toggled off (L3 + R3)" : "toggled off (key)", true, Exit::Hop);
            Message("Off the board.");
            return;
        }
    }

    if (!toggle || g_skate.active) return;
    switch (load) {
    case Load::NotStarted:
    case Load::Loading: Message("Skate 3 is still loading..."); return;
    case Load::Failed: Message("Skate 3 failed to load (see SanAnskateas.log)."); return;
    case Load::Ready: break;
    }
    if (Blocked b = Blocker(ped); b.why) {
        Log("Can't skate: %s", b.why);
        return;
    }
    Start(ped);
}

class SanAnskateas {
public:
    SanAnskateas() {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&Log), &self);
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(self, path, MAX_PATH);
        g_dir = path;
        g_dir.resize(g_dir.find_last_of(L"\\/"));
        LoadConfig();
        LoadCustomization();
        Log("SanAnskateas loaded from %s", Utf8(path).c_str());
        g_dropper.trafficBumps = g_cfg.trafficBumps;
        g_dropper.keep = g_cfg.saveObjects;
        if (!g_dropper.Load(g_cfg.objectsDir, Log)) Log("Dropper: no objects in %s (run Setup)", Utf8(g_cfg.objectsDir).c_str());
        HookSaves();
        LoadXray(g_cfg.objectsDir); // Hall of Meat's bones
        StartTestMode();
        Events::drawingEvent += [] {
            CaptureReplayCigarette();
        };

        if (g_test.enabled) Events::drawingEvent += [] { ReplayAuditWorld(); TestGrab(); };

        Events::initRwEvent += [] {
            Load expected = Load::NotStarted;
            if (g_load.compare_exchange_strong(expected, Load::Loading)) {
                std::thread(LoadEngine).detach();
            }
            StartAudio();
        };
        Events::drawHudEvent += [] {
            RestoreGunDrawing(); // the world (and GTA's weapons) are drawn: its flag back
            if (g_kit.open) {
                DrawCustomization();
            } else if (g_replay.active) {
                DrawReplay(); // a replay's own screen, no HUD
            } else if (g_skate.active) {
                g_perf.Time(Perf::Overlay, [] { DrawXray(); }); // Hall of Meat: under the HUD
                g_perf.Time(Perf::Hud, [] { DrawHud(); });
                g_perf.Time(Perf::Overlay, [] { DrawAimCrosshair(), DrawDropMenu(); });
            } else {
                DrawXray();
                DrawHud();
                DrawAimCrosshair();
                DrawDropMenu();
            }
            if (!g_kit.open) DrawToast();
            if (g_test.enabled) TestScreen();
        };
        // Options > SAN ANSKATEAS in the pause menu.
        SyncMenuOptions();
        settings_menu::Install(g_menuOptions, kMenuOptions, OnMenuOption);
        Log("Settings %s", settings_menu::g.log);
        // Our sounds hold still in the pause menu and while the game is in the background.
        Events::menuDrawingEvent += [] {
            UpdateAudioMix();
            static std::string lastNote = settings_menu::g.log;
            settings_menu::EnsureTable(); // again if something rebuilt the menu
            if (lastNote != settings_menu::g.log) Log("Settings %s", lastNote.assign(settings_menu::g.log).c_str());
            settings_menu::Draw(FrontEndMenuManager);
            if (g_test.enabled) MenuTourFrame();
        };
        Events::onPauseAllSounds += [] {
            g_windowPaused = true;
            UpdateAudioMix();
        };
        Events::onResumeAllSounds += [] {
            g_windowPaused = false;
            UpdateAudioMix();
        };
        // A new game or a loaded save replaces the player ped.
        // (After it: GTA deleted every mission object, ours too; a loaded save's
        // own placed objects are already waiting in g_savedLoad.)
        Events::reInitGameEvent += [] {
            Stop("a game was loaded", false);
            g_kit.open = false;
            g_kit.previewRow = -1;
            g_kit.publishedGesture = -1;
            g_kit.clothes = nullptr;
            g_kit.clothesSaved = false;
            g_kit.choice[SkaterOutfit] = 0;
            g_dropper.Forget(g_api);
        };
        Events::processScriptsEvent += [] { OnFrame(); };
        Events::gameProcessEvent += [] {
            // (A replay: where he was then. PlaceCJ's live spot made GTA cull
            // him whenever a replay camera faced away from it, test 2026-10-12.)
            if (g_skate.active && FindPlayerPed(-1) == g_skate.ped) {
                if (g_replay.active) ReplayPlaceWorld(g_skate.ped);
                else PlaceCJ(g_skate.ped);
            }
            MarkAimTarget();
        };
        Events::pedRenderEvent += [](CPed* ped) {
            bool ours = g_skate.active && ped == g_skate.ped;
            RwV3d root{};
            if(ours)ped->GetBonePosition(root,0,false);
            if (ours) g_perf.Time(Perf::Rig, [&] { ApplyRig(ped); });
            else { ApplyRig(ped); ReplayRenderPed(ped); }

            UpdateRastaSmoke(ped);
            if (ours) g_perf.Time(Perf::Board, [&] { DrawBoard();

                char shadowTrace[8]={};

                if(GetEnvironmentVariableA(
                    "SK_SHADOW_TRACE",
                    shadowTrace,
                    sizeof shadowTrace
                ) && shadowTrace[0]=='1' &&
                    CTimer::m_FrameCounter%120==0)
                {
                    auto* shadow=ped->m_pShadowData;

                    if(shadow) {
                        Log(
                            "NativeShadow available=1 created=%d ownerMatch=%d intensity=%u objectType=%u",
                            shadow->m_bCreated?1:0,
                            shadow->m_pOwner==ped?1:0,
                            static_cast<unsigned>(shadow->m_nIntensity),
                            shadow->m_nRwObjectType
                        );
                    } else {
                        Log("NativeShadow available=0");
                    }
                } });
        };
        Events::d3dLostEvent += [] { ReleaseNativeBoardCaster(); ReleaseBoardStates(), ReleaseXrayStates(), ReleaseReplayEffects(), ReleaseSkaterShadow(); }; // before the device resets (alt-tab, resolution)
        g_cameraHooked = HookCameraProcess();

        Log(
            HookReplayShadowRoot()
            ? "ReplayShadowRootHook installed"
            : "ReplayShadowRootHook NOT installed"
        );

        Log(
            HookReplayShadowProjection()
            ? "ReplayShadowProjectionHook installed"
            : "ReplayShadowProjectionHook NOT installed"
        );

        Log(
            HookNativeShadowUpdate()
            ? "NativeShadowHook installed"
            : "NativeShadowHook NOT installed"
        );
        Log(g_cameraHooked ? "Camera hook installed" : "Camera hook NOT installed (unexpected code at 0x52B90A); Skate camera off");
    }
} g_plugin;

} // namespace
