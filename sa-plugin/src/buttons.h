// Button prompts drawn as controller icons, in the style of the player's pad:
// Xbox 360 (glossy A/B/X/Y in green, red, blue and amber; LB/RB, LT/RT,
// sticks, D-pad, BACK/START) or PlayStation 2/3 (dark buttons with a green
// triangle, red circle, blue cross and pink square; L1/R1, L2/R2, L3/R3,
// SELECT/START). Keyboard keys are light key caps. All drawn here from
// shapes and GTA's font, nothing copied from any game or console.
//
// Text with prompts: "{A}", "{B}", "{X}", "{Y}", "{LB}", "{RB}", "{LT}",
// "{RT}", "{LS}", "{RS}" (sticks), "{L3}", "{R3}" (stick clicks), "{DPAD}",
// "{UP}", "{DOWN}", "{LEFT}", "{RIGHT}", "{BACK}", "{START}", "{KEY:J}".
// The logical buttons are XInput's: A is the bottom face button (PlayStation
// cross), B the right (circle), X the left (square), Y the top (triangle).
//
// Detection: a Sony pad (USB/Bluetooth vendor 054C) among the HID devices
// means PlayStation icons, anything else Xbox. DS4Windows with HidHide hides
// the real pad, so players pick the style in the menu too (auto/Xbox/PS).
#pragma once

#include "plugin.h"
#include "CFont.h"
#include "CSprite2d.h"

#include <cmath>
#include <string>
#include <vector>

namespace buttons {

enum class Style { Xbox, PlayStation };
enum class Btn { A, B, X, Y, LB, RB, LT, RT, LS, RS, L3, R3, DPad, Up, Down, Left, Right, Back, Start, Key, None };

inline Style g_style = Style::Xbox;

// --------------------------------------------------------------- detection

// True if a Sony (vendor 054C) controller is plugged in or paired.
inline bool SonyPadPresent() {
    UINT count = 0;
    if (GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || count == 0) return false;
    std::vector<RAWINPUTDEVICELIST> list(count);
    if (GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST)) == static_cast<UINT>(-1)) return false;
    for (UINT i = 0; i < count; i++) {
        if (list[i].dwType != RIM_TYPEHID) continue;
        char name[512] = {};
        UINT size = sizeof(name);
        if (GetRawInputDeviceInfoA(list[i].hDevice, RIDI_DEVICENAME, name, &size) == static_cast<UINT>(-1)) continue;
        for (char* c = name; *c; c++) *c = static_cast<char>(toupper(static_cast<unsigned char>(*c)));
        if (strstr(name, "VID_054C") || strstr(name, "VID&0002054C")) return true; // USB, Bluetooth
    }
    return false;
}

// ----------------------------------------------------------------- drawing

constexpr float kPi = 3.14159265f;

// Untextured screen triangles, drawn together.
class Tris {
public:
    void Tri(float ax, float ay, CRGBA ac, float bx, float by, CRGBA bc, float cx, float cy, CRGBA cc) {
        if (v_.size() + 3 > 3000) return;
        Put(ax, ay, ac);
        Put(bx, by, bc);
        Put(cx, cy, cc);
    }
    void Quad(float ax, float ay, float bx, float by, float cx, float cy, float dx, float dy, CRGBA c) {
        Tri(ax, ay, c, bx, by, c, cx, cy, c);
        Tri(ax, ay, c, cx, cy, c, dx, dy, c);
    }
    // A disc, `inner` at the middle shading to `outer` at the edge.
    void Disc(float cx, float cy, float r, CRGBA inner, CRGBA outer, int segments = 20) {
        for (int i = 0; i < segments; i++) {
            float a0 = 2.f * kPi * i / segments, a1 = 2.f * kPi * (i + 1) / segments;
            Tri(cx, cy, inner, cx + r * std::cos(a0), cy + r * std::sin(a0), outer, cx + r * std::cos(a1), cy + r * std::sin(a1), outer);
        }
    }
    void Ring(float cx, float cy, float r0, float r1, CRGBA c, int segments = 20) {
        for (int i = 0; i < segments; i++) {
            float a0 = 2.f * kPi * i / segments, a1 = 2.f * kPi * (i + 1) / segments;
            float c0 = std::cos(a0), s0 = std::sin(a0), c1 = std::cos(a1), s1 = std::sin(a1);
            Quad(cx + r0 * c0, cy + r0 * s0, cx + r1 * c0, cy + r1 * s0, cx + r1 * c1, cy + r1 * s1, cx + r0 * c1, cy + r0 * s1, c);
        }
    }
    // A rounded rectangle, `top` colour shading to `bottom`.
    void RoundRect(float x0, float y0, float x1, float y1, float r, CRGBA top, CRGBA bottom) {
        r = std::fmin(r, std::fmin((x1 - x0), (y1 - y0)) * 0.5f);
        auto at = [&](float y) {
            float t = (y - y0) / std::fmax(1.f, y1 - y0);
            return CRGBA(static_cast<unsigned char>(top.r + (bottom.r - top.r) * t), static_cast<unsigned char>(top.g + (bottom.g - top.g) * t),
                         static_cast<unsigned char>(top.b + (bottom.b - top.b) * t), static_cast<unsigned char>(top.a + (bottom.a - top.a) * t));
        };
        Tri(x0 + r, y0, at(y0), x1 - r, y0, at(y0), x1 - r, y1, at(y1));
        Tri(x0 + r, y0, at(y0), x1 - r, y1, at(y1), x0 + r, y1, at(y1));
        Tri(x0, y0 + r, at(y0 + r), x0 + r, y0 + r, at(y0 + r), x0 + r, y1 - r, at(y1 - r));
        Tri(x0, y0 + r, at(y0 + r), x0 + r, y1 - r, at(y1 - r), x0, y1 - r, at(y1 - r));
        Tri(x1 - r, y0 + r, at(y0 + r), x1, y0 + r, at(y0 + r), x1, y1 - r, at(y1 - r));
        Tri(x1 - r, y0 + r, at(y0 + r), x1, y1 - r, at(y1 - r), x1 - r, y1 - r, at(y1 - r));
        const float corners[4][3] = {{x0 + r, y0 + r, kPi}, {x1 - r, y0 + r, 1.5f * kPi}, {x1 - r, y1 - r, 0.f}, {x0 + r, y1 - r, 0.5f * kPi}};
        for (const auto& k : corners) {
            for (int i = 0; i < 4; i++) {
                float a0 = k[2] + i * kPi / 8.f, a1 = a0 + kPi / 8.f;
                float ya = k[1] + r * std::sin(a0), yb = k[1] + r * std::sin(a1);
                Tri(k[0], k[1], at(k[1]), k[0] + r * std::cos(a0), ya, at(ya), k[0] + r * std::cos(a1), yb, at(yb));
            }
        }
    }
    void Line(float x0, float y0, float x1, float y1, float t, CRGBA c) {
        float dx = x1 - x0, dy = y1 - y0, len = std::sqrt(dx * dx + dy * dy);
        if (len < 0.01f) return;
        float nx = -dy / len * t * 0.5f, ny = dx / len * t * 0.5f;
        Quad(x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny, c);
    }
    void Draw() {
        if (v_.empty()) return;
        void *cull = nullptr, *shade = nullptr;
        bool gotCull = RwRenderStateGet(rwRENDERSTATECULLMODE, &cull) != 0;
        bool gotShade = RwRenderStateGet(rwRENDERSTATESHADEMODE, &shade) != 0;
        RwRenderStateSet(rwRENDERSTATECULLMODE, reinterpret_cast<void*>(rwCULLMODECULLNONE));
        RwRenderStateSet(rwRENDERSTATESHADEMODE, reinterpret_cast<void*>(rwSHADEMODEGOURAUD));
        RwRenderStateSet(rwRENDERSTATETEXTURERASTER, nullptr);
        RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, reinterpret_cast<void*>(TRUE));
        RwRenderStateSet(rwRENDERSTATESRCBLEND, reinterpret_cast<void*>(rwBLENDSRCALPHA));
        RwRenderStateSet(rwRENDERSTATEDESTBLEND, reinterpret_cast<void*>(rwBLENDINVSRCALPHA));
        RwIm2DRenderPrimitive(rwPRIMTYPETRILIST, v_.data(), static_cast<RwInt32>(v_.size()));
        if (gotCull) RwRenderStateSet(rwRENDERSTATECULLMODE, cull);
        if (gotShade) RwRenderStateSet(rwRENDERSTATESHADEMODE, shade);
        v_.clear();
    }

private:
    std::vector<RwIm2DVertex> v_;
    void Put(float x, float y, CRGBA c) {
        RwIm2DVertex p{};
        RwIm2DVertexSetScreenX(&p, x);
        RwIm2DVertexSetScreenY(&p, y);
        RwIm2DVertexSetScreenZ(&p, CSprite2d::NearScreenZ);
        RwIm2DVertexSetRecipCameraZ(&p, CSprite2d::RecipNearClip);
        RwIm2DVertexSetU(&p, 0.f, CSprite2d::RecipNearClip);
        RwIm2DVertexSetV(&p, 0.f, CSprite2d::RecipNearClip);
        RwIm2DVertexSetIntRGBA(&p, c.r, c.g, c.b, c.a);
        v_.push_back(p);
    }
};

// Text inside a glyph, centred on (cx, cy), `h` pixels tall (GTA's font, so
// it draws after the shapes, on top of them).
inline void Label(float cx, float cy, float h, const char* text, CRGBA colour, bool edge = true) {
    CFont::SetFontStyle(FONT_SUBTITLES);
    CFont::SetProportional(true);
    CFont::SetBackground(false, false);
    CFont::SetOrientation(ALIGN_CENTER);
    CFont::SetCentreSize(SCREEN_WIDTH * 2.f);
    CFont::SetWrapx(SCREEN_WIDTH * 2.f);
    float sy = h / 18.f;
    CFont::SetScale(sy * 0.55f, sy);
    CFont::SetEdge(edge ? 1 : 0);
    CFont::SetDropColor(CRGBA(0, 0, 0, colour.a));
    CFont::SetColor(colour);
    CFont::PrintString(cx, cy - h * 0.42f, text);
}

inline CRGBA Mix(CRGBA a, float k) { // lighter (k > 0) or darker (k < 0)
    auto f = [&](unsigned char v) {
        float x = k > 0.f ? v + (255 - v) * k : v * (1.f + k);
        return static_cast<unsigned char>(std::fmin(255.f, std::fmax(0.f, x)));
    };
    return CRGBA(f(a.r), f(a.g), f(a.b), a.a);
}

// A glyph's width for height h (it's drawn h tall, centred on its line).
inline float Width(Btn b, float h, const std::string& key = "") {
    switch (b) {
    case Btn::LB: case Btn::RB: case Btn::LT: case Btn::RT: return h * 1.55f;
    case Btn::Back: case Btn::Start: return h * (g_style == Style::PlayStation && b == Btn::Back ? 2.6f : 2.25f);
    case Btn::Key: return std::fmax(h, h * 0.45f * key.size() + h * 0.5f);
    default: return h;
    }
}

// Draws a glyph with its left edge at x, centred on cy. Returns its width.
inline float Draw(Btn b, float x, float cy, float h, const std::string& key = "", unsigned char alpha = 255) {
    Tris t;
    float w = Width(b, h, key), cx = x + w * 0.5f, r = h * 0.5f;
    bool ps = g_style == Style::PlayStation;
    auto A = [&](CRGBA c) { return CRGBA(c.r, c.g, c.b, static_cast<unsigned char>(c.a * alpha / 255)); };
    const CRGBA white = A(CRGBA(255, 255, 255, 255)), rim = A(CRGBA(12, 12, 12, 235));
    switch (b) {
    case Btn::A: case Btn::B: case Btn::X: case Btn::Y: {
        if (!ps) { // Xbox 360: a glossy coloured button with its letter
            CRGBA c = b == Btn::A ? CRGBA(96, 186, 46, 255) : b == Btn::B ? CRGBA(222, 50, 44, 255) : b == Btn::X ? CRGBA(34, 112, 222, 255)
                                                                                                       : CRGBA(246, 182, 22, 255);
            t.Disc(cx, cy, r, rim, rim);
            t.Disc(cx, cy - r * 0.08f, r * 0.84f, A(Mix(c, 0.45f)), A(Mix(c, -0.25f)));
            t.Draw();
            const char* letter = b == Btn::A ? "A" : b == Btn::B ? "B" : b == Btn::X ? "X" : "Y";
            Label(cx, cy, h * 0.78f, letter, white);
        } else { // PlayStation: a dark button with its coloured symbol
            t.Disc(cx, cy, r, A(CRGBA(70, 70, 76, 255)), rim);
            t.Disc(cx, cy, r * 0.82f, A(CRGBA(44, 44, 50, 255)), A(CRGBA(24, 24, 28, 255)));
            float s = r * 0.48f, k = h * 0.09f;
            if (b == Btn::A) { // cross, blue
                CRGBA c = A(CRGBA(122, 170, 236, 255));
                t.Line(cx - s, cy - s, cx + s, cy + s, k, c);
                t.Line(cx - s, cy + s, cx + s, cy - s, k, c);
            } else if (b == Btn::B) { // circle, red
                t.Ring(cx, cy, s * 0.8f, s * 0.8f + k, A(CRGBA(238, 82, 86, 255)));
            } else if (b == Btn::X) { // square, pink
                CRGBA c = A(CRGBA(236, 130, 196, 255));
                float q = s * 0.82f;
                t.Line(cx - q, cy - q, cx + q, cy - q, k, c);
                t.Line(cx + q, cy - q, cx + q, cy + q, k, c);
                t.Line(cx + q, cy + q, cx - q, cy + q, k, c);
                t.Line(cx - q, cy + q, cx - q, cy - q, k, c);
            } else { // triangle, green
                CRGBA c = A(CRGBA(70, 206, 160, 255));
                float ty = cy - s * 0.95f, by = cy + s * 0.7f, hx = s * 0.95f;
                t.Line(cx, ty, cx + hx, by, k, c);
                t.Line(cx + hx, by, cx - hx, by, k, c);
                t.Line(cx - hx, by, cx, ty, k, c);
            }
            t.Draw();
        }
        return w;
    }
    case Btn::LB: case Btn::RB: case Btn::LT: case Btn::RT: {
        bool trigger = b == Btn::LT || b == Btn::RT;
        float y0 = cy - r * (trigger ? 1.f : 0.72f), y1 = cy + r * (trigger ? 1.f : 0.72f);
        t.RoundRect(x, y0, x + w, y1, trigger ? h * 0.45f : h * 0.3f, rim, rim);
        t.RoundRect(x + h * 0.08f, y0 + h * 0.08f, x + w - h * 0.08f, y1 - h * 0.08f, trigger ? h * 0.38f : h * 0.24f,
                    A(CRGBA(118, 118, 124, 255)), A(CRGBA(52, 52, 58, 255)));
        t.Draw();
        const char* text = ps ? (b == Btn::LB ? "L1" : b == Btn::RB ? "R1" : b == Btn::LT ? "L2" : "R2")
                              : (b == Btn::LB ? "LB" : b == Btn::RB ? "RB" : b == Btn::LT ? "LT" : "RT");
        Label(cx, cy, h * 0.62f, text, white);
        return w;
    }
    case Btn::LS: case Btn::RS: case Btn::L3: case Btn::R3: {
        bool click = b == Btn::L3 || b == Btn::R3, left = b == Btn::LS || b == Btn::L3;
        t.Disc(cx, cy, r, rim, rim);
        t.Disc(cx, cy, r * 0.86f, A(CRGBA(92, 92, 98, 255)), A(CRGBA(40, 40, 46, 255)));
        t.Ring(cx, cy, r * 0.62f, r * 0.7f, A(CRGBA(150, 150, 156, 255)));
        if (click) { // pressed in: a small arrow at the bottom
            float s = r * 0.22f, y = cy + r * 0.72f;
            t.Tri(cx - s, y - s * 0.6f, white, cx + s, y - s * 0.6f, white, cx, y + s * 0.6f, white);
        }
        t.Draw();
        const char* text = ps ? (left ? (click ? "L3" : "L") : (click ? "R3" : "R")) : (left ? "L" : "R");
        Label(cx, cy - (click ? r * 0.1f : 0.f), h * (ps && click ? 0.5f : 0.6f), text, white);
        return w;
    }
    case Btn::DPad: case Btn::Up: case Btn::Down: case Btn::Left: case Btn::Right: {
        float arm = r * 0.36f;
        t.RoundRect(cx - arm, cy - r, cx + arm, cy + r, arm * 0.5f, rim, rim);
        t.RoundRect(cx - r, cy - arm, cx + r, cy + arm, arm * 0.5f, rim, rim);
        CRGBA body = A(CRGBA(96, 96, 102, 255)), lit = A(CRGBA(255, 255, 255, 255));
        float in = h * 0.07f;
        t.RoundRect(cx - arm + in, cy - r + in, cx + arm - in, cy + r - in, arm * 0.4f, body, body);
        t.RoundRect(cx - r + in, cy - arm + in, cx + r - in, cy + arm - in, arm * 0.4f, body, body);
        auto light = [&](float dx, float dy) { // the pressed arm
            float x0 = cx + (dx < 0 ? -r + in : dx > 0 ? arm * 0.6f : -arm + in), x1 = cx + (dx > 0 ? r - in : dx < 0 ? -arm * 0.6f : arm - in);
            float y0 = cy + (dy < 0 ? -r + in : dy > 0 ? arm * 0.6f : -arm + in), y1 = cy + (dy > 0 ? r - in : dy < 0 ? -arm * 0.6f : arm - in);
            t.RoundRect(x0, y0, x1, y1, arm * 0.3f, lit, lit);
        };
        if (b == Btn::Up) light(0, -1);
        if (b == Btn::Down) light(0, 1);
        if (b == Btn::Left) light(-1, 0);
        if (b == Btn::Right) light(1, 0);
        t.Draw();
        return w;
    }
    case Btn::Back: case Btn::Start: {
        t.RoundRect(x, cy - r * 0.62f, x + w, cy + r * 0.62f, r * 0.62f, rim, rim);
        t.RoundRect(x + h * 0.07f, cy - r * 0.62f + h * 0.07f, x + w - h * 0.07f, cy + r * 0.62f - h * 0.07f, r * 0.5f,
                    A(CRGBA(170, 170, 176, 255)), A(CRGBA(90, 90, 96, 255)));
        t.Draw();
        Label(cx, cy, h * 0.5f, b == Btn::Start ? "START" : ps ? "SELECT" : "BACK", white);
        return w;
    }
    case Btn::Key: { // a keyboard key cap
        t.RoundRect(x, cy - r, x + w, cy + r, h * 0.18f, A(CRGBA(40, 40, 40, 235)), A(CRGBA(40, 40, 40, 235)));
        t.RoundRect(x + h * 0.07f, cy - r + h * 0.07f, x + w - h * 0.07f, cy + r - h * 0.14f, h * 0.14f, A(CRGBA(245, 245, 245, 255)),
                    A(CRGBA(196, 196, 196, 255)));
        t.Draw();
        Label(cx, cy - h * 0.04f, h * 0.66f, key.c_str(), A(CRGBA(30, 30, 30, 255)), false);
        return w;
    }
    default:
        return 0.f;
    }
}

// ----------------------------------------------------- text with prompts

inline Btn Parse(const std::string& token, std::string& key) {
    static const struct {
        const char* name;
        Btn b;
    } kNames[] = {{"A", Btn::A},       {"B", Btn::B},       {"X", Btn::X},         {"Y", Btn::Y},       {"LB", Btn::LB},
                  {"RB", Btn::RB},     {"LT", Btn::LT},     {"RT", Btn::RT},       {"LS", Btn::LS},     {"RS", Btn::RS},
                  {"L3", Btn::L3},     {"R3", Btn::R3},     {"DPAD", Btn::DPad},   {"UP", Btn::Up},     {"DOWN", Btn::Down},
                  {"LEFT", Btn::Left}, {"RIGHT", Btn::Right}, {"BACK", Btn::Back}, {"START", Btn::Start}};
    if (token.rfind("KEY:", 0) == 0) {
        key = token.substr(4);
        return Btn::Key;
    }
    for (const auto& n : kNames) {
        if (token == n.name) return n.b;
    }
    return Btn::None;
}

struct Piece {
    bool glyph = false, spaceBefore = false;
    int spaces = 0;   // how many spaces came before it (a wider gap between items: "{A} Set      {B} Done")
    Btn b = Btn::None;
    std::string text; // a word, or a key's name
    float w = 0.f;
};

// GTA's help box text, as CHud::DrawHelpText (0x58B6E0) sets it: the
// subtitles font scaled 0.52 x 1.1 per 640 x 448 screen units, a drop shadow
// one unit down (no outline). `size` 1.1 is GTA's own; u = screen height / 448.
// Widescreen Fix keeps GTA's HUD at 4:3 proportions, so with it the width
// scale follows the height.
inline bool WidescreenFix() {
    static const bool on = GetModuleHandleA("GTASA.WidescreenFix.asi") != nullptr;
    return on;
}

// Widescreen Fix draws GTA's HUD text ~0.857 as big (help lines 26.5 px
// apart at 1280x720 against 31 for the plain scale).
inline float HudTextScale() { return WidescreenFix() ? 0.857f : 1.f; }

inline void TextFont(float size, float u, CRGBA colour, eFontAlignment align = ALIGN_LEFT) {
    float perWidth = WidescreenFix() ? u * 448.f / 480.f : SCREEN_WIDTH / 640.f;
    size *= HudTextScale();
    CFont::SetFontStyle(FONT_SUBTITLES);
    CFont::SetProportional(true);
    CFont::SetBackground(false, false);
    CFont::SetOrientation(align);
    CFont::SetWrapx(SCREEN_WIDTH * 2.f);
    CFont::SetCentreSize(SCREEN_WIDTH * 2.f);
    CFont::SetRightJustifyWrap(0.f);
    CFont::SetScale(size * (0.52f / 1.1f) * perWidth, size * u);
    CFont::SetEdge(0);
    CFont::SetDropShadowPosition(1);
    CFont::SetDropColor(CRGBA(0, 0, 0, colour.a));
    CFont::SetColor(colour);
}

// One line of GTA help box text (no prompts).
inline void HelpText(float x, float y, float size, float u, const std::string& text, CRGBA colour, eFontAlignment align = ALIGN_LEFT) {
    TextFont(size, u, colour, align);
    CFont::PrintString(x, y, text.c_str());
    CFont::SetDropShadowPosition(0);
}

inline std::vector<Piece> Pieces(const std::string& s, float size, float u, float glyphH) {
    std::vector<Piece> out;
    TextFont(size, u, CRGBA(255, 255, 255, 255));
    int space = 0;
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == ' ') {
            space++;
            i++;
            continue;
        }
        Piece p;
        p.spaceBefore = space > 0 && !out.empty();
        p.spaces = out.empty() ? 0 : space;
        space = 0;
        if (s[i] == '{') {
            size_t end = s.find('}', i);
            if (end != std::string::npos) {
                p.b = Parse(s.substr(i + 1, end - i - 1), p.text);
                if (p.b != Btn::None) {
                    p.glyph = true;
                    p.w = Width(p.b, glyphH, p.text);
                    out.push_back(p);
                    i = end + 1;
                    continue;
                }
            }
        }
        size_t end = s.find_first_of(" {", i + 1);
        if (end == std::string::npos) end = s.size();
        p.text = s.substr(i, end - i);
        p.w = CFont::GetStringWidth(p.text.c_str(), true);
        out.push_back(p);
        i = end;
    }
    return out;
}

// Lays out text with prompts in lines at most `maxW` wide; with `draw`,
// draws it from (x, y) (top). Returns the height (and the widest line).
inline float Rich(const std::string& s, float x, float y, float size, float u, CRGBA colour, float maxW, bool draw, float* widest = nullptr,
                  unsigned char alpha = 255) {
    // Icons a little taller than the letters (GTA's help lines are ~15 x size units apart).
    float k = size * u * HudTextScale();
    float lineH = 17.5f * k, glyphH = 16.f * k, space = 3.2f * k;
    std::vector<Piece> pieces = Pieces(s, size, u, glyphH);
    float cx = 0.f, cy = 0.f, wide = 0.f;
    for (const Piece& p : pieces) {
        float gap = p.spaceBefore ? space * static_cast<float>(std::min(p.spaces, 6)) : (p.glyph && cx > 0.f ? space * 0.5f : 0.f);
        if (cx > 0.f && cx + gap + p.w > maxW) {
            cx = 0.f;
            cy += lineH;
            gap = 0.f;
        }
        cx += gap;
        if (draw) {
            if (p.glyph) {
                Draw(p.b, x + cx, y + cy + lineH * 0.5f, glyphH, p.text, alpha);
            } else {
                HelpText(x + cx, y + cy + lineH * 0.5f - 7.5f * k, size, u, p.text, colour);
            }
        }
        cx += p.w + (p.glyph ? space * 0.4f : 0.f);
        wide = std::fmax(wide, cx);
    }
    if (widest) *widest = wide;
    return pieces.empty() ? 0.f : cy + lineH;
}

} // namespace buttons
