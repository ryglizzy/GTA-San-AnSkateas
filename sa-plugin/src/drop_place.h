// The object dropper's placement rules, kept free of the game so
// tests/drop_place_test.cpp can check them: the 5-degree rotation grid, how
// the preview follows the ground's slope, and how far it sinks into the
// ground (it's crammed down so nothing leaves a gap to catch a wheel).
#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

namespace drop_place {

constexpr int kStep = 5;                 // degrees per LB/RB press: every angle sits on this grid
constexpr int kMaxSlope = 30;            // steepest ground slope the preview tilts to follow (degrees)
constexpr float kSlopeHysteresis = 1.f;  // degrees past halfway before the followed slope changes step
constexpr float kBury = 0.3f;            // m: crammed no deeper than this below where most of it touches
constexpr float kContactBand = 0.05f;    // m: base points this close to its lowest (after its own tilt) meet the ground

// An angle on the grid, in -175..180 degrees.
inline int Wrap(int deg) {
    deg %= 360;
    if (deg > 180) deg -= 360;
    if (deg <= -180) deg += 360;
    return deg;
}

// `presses` steps of kStep from `deg` (an angle already on the grid).
inline int Step(int deg, int presses) { return Wrap(deg + presses * kStep); }

// The grid angle nearest `deg`.
inline int Snap(float deg) { return Wrap(static_cast<int>(std::lround(deg / kStep)) * kStep); }

inline bool OnGrid(int deg) { return deg % kStep == 0 && deg > -180 && deg <= 180; }

// The ground slope the preview follows, on the grid: it moves to the step
// nearest `raw` only once `raw` is clearly nearer it than `current` (so it
// doesn't flicker between two steps), and never past kMaxSlope.
inline int FollowSlope(int current, float raw) {
    if (!std::isfinite(raw)) return current;
    raw = std::clamp(raw, static_cast<float>(-kMaxSlope), static_cast<float>(kMaxSlope));
    if (std::fabs(raw - static_cast<float>(current)) < kStep * 0.5f + kSlopeHysteresis) return current;
    return Snap(raw);
}

// Ground heights on a 3 x 3 grid under the preview (rows back to front
// along its forward axis, columns left to right along its right axis),
// `spanForward` and `spanRight` metres between neighbours.
struct Grid {
    float h[3][3] = {};
    bool found[3][3] = {};
    float spanForward = 1.f, spanRight = 1.f;
};

// The middle of the found heights in one row or column (a curb or a bin
// under one corner doesn't tilt it); false with none.
inline bool Median(const float* v, const bool* found, int stride, float& out) {
    float x[3];
    int n = 0;
    for (int i = 0; i < 3; i++) {
        if (found[i * stride]) x[n++] = v[i * stride];
    }
    if (n == 0) return false;
    std::sort(x, x + n);
    out = n == 2 ? 0.5f * (x[0] + x[1]) : x[n / 2];
    return true;
}

// The slope under the grid as pitch (its front up, degrees) and roll (its
// right side down, degrees), the angles Rotation(yaw, pitch, roll) takes:
// pitch = atan(rise forward), roll = asin(-rise right / |normal|).
inline void SlopeOf(const Grid& g, float& pitchDeg, float& rollDeg) {
    pitchDeg = rollDeg = 0.f;
    float back, front, left, right;
    bool f = Median(&g.h[0][0], &g.found[0][0], 1, back) && Median(&g.h[2][0], &g.found[2][0], 1, front);
    bool r = Median(&g.h[0][0], &g.found[0][0], 3, left) && Median(&g.h[0][2], &g.found[0][2], 3, right);
    float sf = f ? (front - back) / (2.f * g.spanForward) : 0.f;
    float sr = r ? (right - left) / (2.f * g.spanRight) : 0.f;
    const float toDeg = 180.f / 3.14159265f;
    pitchDeg = std::atan(sf) * toDeg;
    rollDeg = std::asin(std::clamp(-sr / std::sqrt(1.f + sf * sf + sr * sr), -1.f, 1.f)) * toDeg;
}

// Which base points meet the ground: those within kContactBand of the
// lowest, by their heights with only the player's own tilt applied (a
// tilted down-rail stands on its low end; a flat one on all of its base).
inline std::vector<bool> Contacts(const std::vector<float>& tiltedHeights) {
    std::vector<bool> out(tiltedHeights.size(), false);
    if (tiltedHeights.empty()) return out;
    float low = *std::min_element(tiltedHeights.begin(), tiltedHeights.end());
    for (size_t i = 0; i < out.size(); i++) out[i] = tiltedHeights[i] <= low + kContactBand;
    return out;
}

// The height the preview rests at. Per contact point, `ground` is the rest
// height that puts that point on the map's ground (NaN: no ground under
// it) and `stack` the same for a dropped object under it (NaN: none).
// Crammed: the lowest ground one (no gap under any of its base; bumps just
// poke into it), but no more than kBury below the middle one (a hole or a
// drop under one end doesn't swallow it). Dropped objects hold it up
// (stacking). False with nothing at all under it.
inline bool Rest(const std::vector<float>& ground, const std::vector<float>& stack, float& rest) {
    std::vector<float> g;
    for (float v : ground) {
        if (std::isfinite(v)) g.push_back(v);
    }
    float best = -INFINITY;
    if (!g.empty()) {
        std::sort(g.begin(), g.end());
        best = std::max(g.front(), g[g.size() / 2] - kBury);
    }
    for (float v : stack) {
        if (std::isfinite(v)) best = std::max(best, v);
    }
    if (!std::isfinite(best)) return false;
    rest = best;
    return true;
}

} // namespace drop_place
