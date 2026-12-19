// The automated test's script (gta-sa.exe -sktest <file>): what to set up,
// which pad input the skater gets step by step, and when to photograph CJ.
// One command per line; '#' starts a comment.
//
//   load 2                    save slot loaded from the main menu (1-8)
//   place x y z|ground deg    teleport CJ (SA heading: 0 faces north)
//   clock 12 0                game time, then held there
//   weather 1                 forced weather type
//   tuning 0.5 0.5            ArmElbowFollow ShoulderFollow
//   wait 60                   game frames, e.g. for streaming
//   skate / unskate           get on / off the board
//   restart                   restart the Skate engine (as Ctrl + J does); the
//                             next command waits until it's ready again
//   respawn x y z deg         the skater is put there as Skate's respawn does
//                             (no world built for him first)
//   car 400 15 0 12           a driverless car of that model 15 m ahead of the
//                             skater and 0 m to his left, rolling at him at 12 m/s
//                             (held until it hits him; a negative speed is
//                             one push, then it rolls and brakes by itself)
//   idle 30                   engine steps (60 a second of game time) with no input
//   pad 30 A rs=0,-1 lt=1     engine steps holding buttons, sticks (-1..1), triggers (0..1)
//   freerun 600               frames stepped as when playing: sk_update_async,
//                             the engine on its own thread reading the real pad
//   shoot name angles=0,90 dist=3 height=0.3 fov=45 target=1.1
//                             freeze and photograph CJ from those angles
//                             (degrees round him, 0 = ahead of the board);
//                             aim=24 looks at that SA bone instead (24/34: right/left hand)
//   env SK_HELPER 0.5         set an environment variable (skate_ffi reads
//                             SK_* rig constants from them each frame)
//   screen name               photograph the whole screen as the player sees
//                             it, HUD included (Skate's camera, nothing frozen)
//   radio sk8fm|off|7         tune the skate radio (7: a GTA station number),
//                             as LB + D-pad left/right does
//   drop 5 4 0 90 0 0         object dropper: kind 5 (objects.txt line) on the
//                             ground 4 m ahead of CJ and 0 m to his left, turned
//                             90 degrees from his heading, then pitch and roll
//   dropclear                 removes every dropped object
//   dropkey LB X              presses buttons on the object dropper menu's pad
//                             (held 2 frames, then let go): LB X opens it, A
//                             drops, DOWN/RIGHT pick, B closes; LB alone is
//                             held a second, so a screen right after shows the hint
//   dropkey ls=0,1 for=90     the menu's left stick (-1..1) held 90 frames
//   weapon 22 200             gives CJ a weapon (type, ammo) and takes it out
//   ped 7 10 0                a pedestrian (model) 10 m ahead, 0 m left
//   despawn                   removes only the test peds and last test car
//   pedlog                    logs the health of the peds `ped` made
//   aimhold RB LB rs=0.5,0    holds aiming buttons/right stick until the next
//                             aimhold (`aimhold none` lets go); doesn't wait
//   gesture ID SLOT           test-only assignment (ID 0-36, D-pad slot 0-3);
//                             input still travels through UpdateCustomization
//   checkgesture ID           assert current native gesture (-1 means inactive)
//   gtaanim 15 224 0.2        GTA's animation (group, id) held at 0.2 s on CJ on foot; logs
//                             each hand's gun roll from upright (reference poses)
//   skill 69 1000             sets a weapon skill stat (69 pistol, 73 sawn-off, 75 micro SMG;
//                             1000 = hitman: GTA gives him two of the gun)
//   option 3 1                sets pause-menu option 3 (0-based: difficulty,
//                             camera, trucks, traffic bumps, button icons,
//                             lock-on, stance, save placed objects) to choice 1; the
//                             player's own settings come back when the test ends
//   replay open               opens the replay (as BACK does); also close, play,
//                             pause, camera N (the clip's: 0 Game, 1 Follow,
//                             2 Tripod, 3 Free, 4-7 Skate 3's replay cameras),
//                             seek S (s from its start), speed X (held, as the
//                             triggers), marker (X: place / delete), in, out,
//                             menu, hide, next, previous, clipspeed X,
//                             clipeffect N (0 none ... 12: kReplayEffectNames) (while
//                             it shows, use `wait`: the engine doesn't step)
//   savegame 7                saves the game in slot 7 as the menu does (our
//                             objects file too); `savegame 7 raw` = GTA's save
//                             alone, our objects left in its world
//   droplog                   logs the placed objects and any of our models in
//                             GTA's object pool
//   quit
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

struct TestCommand {
    enum class Kind { Despawn, Load, Place, Clock, Weather, Tuning, Wait, Skate, Unskate, Restart, Respawn, Car, Pad, Shoot, Screen, Radio, Env, Find, DumpWorld, Wanted, MenuTour, Drop, DropClear, Option, DropKey, Weapon, Ped, PedLog, Driver, AimHold, TowCar, Drive, Roll, GtaAnim, Skill, Replay, SaveGame, DropLog, Gesture, CheckGesture, Quit };
    Kind kind = Kind::Quit;
    int line = 0;
    int count = 0;       // Load: slot; Wait: frames; Pad: engine steps
    float args[6] = {};  // Place, Respawn: x y z heading; Car: model ahead left speed; Clock: hours minutes; Weather: type; Tuning: elbow shoulder; Drop: kind ahead left yaw pitch roll
    bool ground = false; // Place: z found on the ground
    bool freerun = false; // Pad: the engine steps as when playing (sk_update_async, reading the real pad), count = frames
    uint16_t buttons = 0;
    uint8_t triggers[2] = {};
    int16_t left[2] = {}, right[2] = {};
    std::string name; // Shoot; Env: the variable (its value is args[0])
    std::vector<float> angles;
    float distance = 3.f, height = 0.3f, fov = 45.f, target = 1.1f;
    int aim = 0; // Shoot: SA bone ID to look at, 0 = his body
};

namespace test_script {

inline bool Number(const std::string& s, float& out) {
    char* end = nullptr;
    out = std::strtof(s.c_str(), &end);
    return end && end != s.c_str() && *end == '\0' && std::isfinite(out);
}

inline bool Numbers(const std::string& s, std::vector<float>& out) {
    out.clear();
    std::stringstream in(s);
    std::string part;
    while (std::getline(in, part, ',')) {
        float v;
        if (!Number(part, v)) return false;
        out.push_back(v);
    }
    return !out.empty();
}

inline int16_t Axis(float v) {
    v = std::fmax(-1.f, std::fmin(1.f, v));
    return static_cast<int16_t>(std::lround(v * 32767.f));
}

inline uint16_t Button(const std::string& name) {
    static const struct {
        const char* name;
        uint16_t bit;
    } kButtons[] = {
        {"UP", 0x0001}, {"DOWN", 0x0002}, {"LEFT", 0x0004}, {"RIGHT", 0x0008}, {"START", 0x0010},
        {"BACK", 0x0020}, {"LS", 0x0040},  {"RS", 0x0080},   {"L3", 0x0040},    {"R3", 0x0080},   {"LB", 0x0100},    {"RB", 0x0200},
        {"A", 0x1000},  {"B", 0x2000},    {"X", 0x4000},    {"Y", 0x8000},
    };
    for (const auto& b : kButtons) {
        if (name == b.name) return b.bit;
    }
    return 0;
}

} // namespace test_script

inline bool ParseTestScript(const std::string& text, std::vector<TestCommand>& out, std::string& error) {
    using namespace test_script;
    using Kind = TestCommand::Kind;
    out.clear();
    std::stringstream lines(text.rfind("\xEF\xBB\xBF", 0) == 0 ? text.substr(3) : text); // skip a UTF-8 BOM
    std::string raw;
    int number = 0;
    auto fail = [&](const std::string& why) {
        error = "line " + std::to_string(number) + ": " + why;
        return false;
    };
    while (std::getline(lines, raw)) {
        number++;
        raw = raw.substr(0, raw.find('#'));
        std::stringstream words(raw);
        std::vector<std::string> w;
        for (std::string word; words >> word;) w.push_back(word);
        if (w.empty()) continue;
        TestCommand c;
        c.line = number;
        const std::string& verb = w[0];
        auto args = [&](size_t n) {
            if (w.size() != n + 1) return false;
            for (size_t i = 0; i < n; i++) {
                if (!Number(w[i + 1], c.args[i])) return false;
            }
            return true;
        };
        auto steps = [&]() {
            float v;
            if (w.size() < 2 || !Number(w[1], v) || v < 0.f || v > 100000.f) return false;
            c.count = static_cast<int>(v);
            return true;
        };
        if (verb == "load") {
            c.kind = Kind::Load;
            if (!steps() || w.size() != 2 || c.count < 1 || c.count > 8) return fail("load takes a save slot, 1-8");
        } else if (verb == "place") {
            c.kind = Kind::Place;
            if (w.size() == 5 && w[3] == "ground") {
                c.ground = true;
                w[3] = "0";
            }
            if (!args(4)) return fail("place takes x y z|ground heading");
        } else if (verb == "respawn") {
            c.kind = Kind::Respawn;
            if (!args(4)) return fail("respawn takes x y z heading");
        } else if (verb == "car") {
            c.kind = Kind::Car;
            if (!args(4)) return fail("car takes a model, metres ahead and to the left, and a speed");
        } else if (verb == "towcar") {
            c.kind = Kind::TowCar;
            // A 4th value 1: turned round (a regular rider's "ahead", the board's own
            // way, is behind him: since the stance setting, 2026-10-13).
            if (!args(3) && !args(4)) return fail("towcar takes a model, metres ahead and to the left (and 1: facing the other way)");
        } else if (verb == "roll") {
            c.kind = Kind::Roll;
            if (!args(1)) return fail("roll takes a speed (m/s along the board; negative: fakie)");
        } else if (verb == "skill") {
            c.kind = Kind::Skill;
            if (!args(2)) return fail("skill takes a stat (69 pistol, 70 silenced, 73 sawn-off, 75 micro SMG...) and a value (1000: hitman)");
        } else if (verb == "gtaanim") {
            c.kind = Kind::GtaAnim;
            if (!args(3)) return fail("gtaanim takes an anim group, an anim id and a time (s): GTA's animation held on CJ on foot; logs each gun's roll");
        } else if (verb == "drive") {
            c.kind = Kind::Drive;
            if (!args(3)) return fail("drive takes a speed (m/s), an acceleration (m/s^2) and a turn rate (rad/s, + left)");
        } else if (verb == "clock") {
            c.kind = Kind::Clock;
            if (!args(2)) return fail("clock takes hours minutes");
        } else if (verb == "weather") {
            c.kind = Kind::Weather;
            if (!args(1)) return fail("weather takes a weather type");
        } else if (verb == "tuning") {
            c.kind = Kind::Tuning;
            if (!args(2)) return fail("tuning takes elbow and shoulder follow");
        } else if (verb == "env") {
            c.kind = Kind::Env;
            if (w.size() != 3 || !Number(w[2], c.args[0])) return fail("env takes a name and a number");
            c.name = w[1];
        } else if (verb == "wait") {
            c.kind = Kind::Wait;
            if (!steps() || w.size() != 2) return fail("wait takes a number of frames");
        } else if (verb == "skate" || verb == "unskate" || verb == "restart" || verb == "quit") {
            c.kind = verb == "skate" ? Kind::Skate : verb == "unskate" ? Kind::Unskate : verb == "restart" ? Kind::Restart : Kind::Quit;
            if (w.size() != 1) return fail(verb + " takes nothing");
        } else if (verb == "idle" || verb == "pad") {
            c.kind = Kind::Pad;
            if (!steps()) return fail(verb + " takes a number of engine steps first");
            if (verb == "idle" && w.size() != 2) return fail("idle takes only a number of steps");
            for (size_t i = 2; i < w.size(); i++) {
                const std::string& t = w[i];
                std::vector<float> v;
                if (uint16_t bit = Button(t)) {
                    c.buttons |= bit;
                } else if ((t.rfind("ls=", 0) == 0 || t.rfind("rs=", 0) == 0) && Numbers(t.substr(3), v) && v.size() == 2) {
                    int16_t* stick = t[0] == 'l' ? c.left : c.right;
                    stick[0] = Axis(v[0]);
                    stick[1] = Axis(v[1]);
                } else if ((t.rfind("lt=", 0) == 0 || t.rfind("rt=", 0) == 0) && Numbers(t.substr(3), v) && v.size() == 1) {
                    c.triggers[t[0] == 'l' ? 0 : 1] = static_cast<uint8_t>(std::lround(std::fmax(0.f, std::fmin(1.f, v[0])) * 255.f));
                } else {
                    return fail("unknown pad input '" + t + "'");
                }
            }
        } else if (verb == "freerun") {
            c.kind = Kind::Pad;
            c.freerun = true;
            if (!steps() || w.size() != 2) return fail("freerun takes a number of frames");
        } else if (verb == "screen") {
            c.kind = Kind::Screen;
            if (w.size() != 2) return fail("screen takes a name");
            c.name = w[1];
        } else if (verb == "drop") {
            c.kind = Kind::Drop;
            if (!args(6) || c.args[0] < 0.f || c.args[0] != std::floor(c.args[0])) {
                return fail("drop takes a kind number, metres ahead and left, and yaw pitch roll in degrees");
            }
        } else if (verb == "gesture") {
            c.kind = Kind::Gesture;
            if (!args(2) || c.args[0] < 0 || c.args[0] > 36 || c.args[0] != std::floor(c.args[0]) ||
                c.args[1] < 0 || c.args[1] > 3 || c.args[1] != std::floor(c.args[1])) return fail("gesture takes native ID 0-36 and D-pad slot 0-3");
        } else if (verb == "checkgesture") {
            c.kind = Kind::CheckGesture;
            if (!args(1) || c.args[0] < -1 || c.args[0] > 36 || c.args[0] != std::floor(c.args[0])) return fail("checkgesture takes native ID -1-36");
        } else if (verb == "option") {
            c.kind = Kind::Option;
            if (!args(2) || c.args[0] < 0.f || c.args[1] < 0.f || c.args[0] != std::floor(c.args[0]) || c.args[1] != std::floor(c.args[1])) {
                return fail("option takes an option number and a choice number");
            }
        } else if (verb == "dropkey") {
            c.kind = Kind::DropKey;
            for (size_t i = 1; i < w.size(); i++) {
                std::vector<float> v;
                if (uint16_t bit = Button(w[i])) {
                    c.buttons |= bit;
                } else if (w[i].rfind("ls=", 0) == 0 && Numbers(w[i].substr(3), v) && v.size() == 2) {
                    c.left[0] = Axis(v[0]);
                    c.left[1] = Axis(v[1]);
                } else if (w[i].rfind("for=", 0) == 0 && Numbers(w[i].substr(4), v) && v.size() == 1 && v[0] >= 1.f && v[0] <= 10000.f) {
                    c.count = static_cast<int>(v[0]);
                } else {
                    return fail("unknown button '" + w[i] + "'");
                }
            }
            if (!c.buttons && !c.left[0] && !c.left[1]) return fail("dropkey takes buttons or ls=x,y");
        } else if (verb == "weapon") {
            c.kind = Kind::Weapon;
            if (!args(2) || c.args[0] < 0.f || c.args[0] > 46.f) return fail("weapon takes a weapon type (0-46) and ammo");
        } else if (verb == "ped") {
            c.kind = Kind::Ped;
            if (!args(3)) return fail("ped takes a model, metres ahead and to the left");
        } else if (verb == "pedlog") {
            c.kind = Kind::PedLog;
            if (w.size() != 1) return fail("pedlog takes nothing");
        } else if (verb == "savegame") {
            c.kind = Kind::SaveGame;
            if (w.size() == 3 && w[2] == "raw") c.name = "raw", w.pop_back();
            if (!steps() || w.size() != 2 || c.count < 1 || c.count > 8) return fail("savegame takes a save slot, 1-8, and maybe raw");
        } else if (verb == "droplog") {
            c.kind = Kind::DropLog;
            if (w.size() != 1) return fail("droplog takes nothing");
        } else if (verb == "driver") {
            c.kind = Kind::Driver;
            if (w.size() != 1) return fail("driver takes nothing (a ped at the wheel of the last car made)");
        } else if (verb == "aimhold") {
            c.kind = Kind::AimHold;
            for (size_t i = 1; i < w.size(); i++) {
                std::vector<float> v;
                if (w[i] == "none") {
                } else if (uint16_t bit = Button(w[i])) {
                    c.buttons |= bit;
                } else if ((w[i].rfind("rs=", 0) == 0 || w[i].rfind("ls=", 0) == 0) && Numbers(w[i].substr(3), v) && v.size() == 2) {
                    int16_t* stick = w[i][0] == 'l' ? c.left : c.right;
                    stick[0] = Axis(v[0]);
                    stick[1] = Axis(v[1]);
                } else {
                    return fail("aimhold takes buttons, rs=x,y, ls=x,y or none");
                }
            }
        } else if (verb == "despawn") {
            c.kind=Kind::Despawn;
            if(w.size()!=1)return fail("despawn takes nothing (test actors only)");
        } else if (verb == "replay") {
            c.kind = Kind::Replay;
            bool valued = w.size() == 3 && (w[1] == "camera" || w[1] == "seek" || w[1] == "speed" || w[1] == "clipspeed" || w[1] == "clipeffect") && Number(w[2], c.args[0]);
            bool bare = w.size() == 2 && (w[1] == "open" || w[1] == "close" || w[1] == "play" || w[1] == "pause" || w[1] == "marker" || w[1] == "in" ||
                                          w[1] == "out" || w[1] == "menu" || w[1] == "hide" || w[1] == "next" || w[1] == "previous");
            if (!valued && !bare) {
                return fail("replay takes open, close, play, pause, marker, in, out, menu, hide, next, previous, camera N (0-7), seek S (s from its start), "
                            "speed X, clipspeed X or clipeffect N");
            }
            c.name = w[1];
        } else if (verb == "dropclear") {
            c.kind = Kind::DropClear;
            if (w.size() != 1) return fail("dropclear takes nothing");
        } else if (verb == "menutour") {
            c.kind = Kind::MenuTour;
            if (w.size() != 1) return fail("menutour takes nothing");
        } else if (verb == "wanted") {
            c.kind = Kind::Wanted;
            if (!args(1) || c.args[0] < 0.f || c.args[0] > 6.f || c.args[0] != std::floor(c.args[0])) return fail("wanted takes a level, 0-6");
        } else if (verb == "find" || verb == "dumpworld") {
            c.kind = verb == "find" ? Kind::Find : Kind::DumpWorld;
            if (w.size() != 2) return fail(verb + " takes a name");
            c.name = w[1];
        } else if (verb == "radio") {
            c.kind = Kind::Radio;
            float station = 0.f;
            if (w.size() != 2 || (w[1] != "sk8fm" && w[1] != "off" && !(Number(w[1], station) && station >= 1.f && station <= 12.f))) {
                return fail("radio takes sk8fm, off or a GTA station number (1-12)");
            }
            c.name = w[1];
        } else if (verb == "shoot") {
            c.kind = Kind::Shoot;
            if (w.size() < 2 || w[1].find('=') != std::string::npos) return fail("shoot takes a name first");
            c.name = w[1];
            c.angles = {0.f, 90.f, 180.f, 270.f};
            for (size_t i = 2; i < w.size(); i++) {
                size_t eq = w[i].find('=');
                std::string key = w[i].substr(0, eq), value = eq == std::string::npos ? "" : w[i].substr(eq + 1);
                std::vector<float> v;
                if (!Numbers(value, v)) return fail("bad value in '" + w[i] + "'");
                if (key == "angles" && v.size() <= 6) c.angles = v;
                else if (key == "dist" && v.size() == 1) c.distance = v[0];
                else if (key == "height" && v.size() == 1) c.height = v[0];
                else if (key == "fov" && v.size() == 1) c.fov = v[0];
                else if (key == "target" && v.size() == 1) c.target = v[0];
                else if (key == "aim" && v.size() == 1) c.aim = static_cast<int>(v[0]);
                else return fail("unknown shoot setting '" + w[i] + "' (angles takes at most 6)");
            }
        } else {
            return fail("unknown command '" + verb + "'");
        }
        out.push_back(c);
    }
    return true;
}
