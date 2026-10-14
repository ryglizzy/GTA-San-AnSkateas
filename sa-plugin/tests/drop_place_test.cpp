// Unit tests for src/drop_place.h (the object dropper's placement rules).
#include "../src/drop_place.h"

#include <cstdio>
#include <random>

using namespace drop_place;

static int failures = 0;

static void Check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failures++;
}

static bool Near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

int main() {
    // The grid: every press is 5 degrees, and no run of presses leaves it.
    Check(Step(0, 1) == 5 && Step(0, -1) == -5, "a press turns 5 degrees");
    Check(Step(180, 1) == -175 && Step(-175, -1) == 180, "turning past 180 wraps round");
    bool grid = true;
    std::mt19937 rng(7);
    for (int axis = 0; axis < 3; axis++) {
        int a = 0;
        for (int i = 0; i < 10000; i++) {
            a = Step(a, rng() % 2 ? 1 : -1);
            grid &= OnGrid(a);
        }
    }
    Check(grid, "10000 random presses on each axis stay on the 5-degree grid");
    int lap = 0;
    for (int i = 0; i < 72; i++) lap = Step(lap, 1);
    Check(lap == 0, "72 presses come back to where they started");
    Check(Snap(47.3f) == 45 && Snap(-2.4f) == 0 && Snap(-2.6f) == -5 && Snap(178.f) == 180, "camera headings snap to the grid");
    bool snapped = true;
    for (float d = -400.f; d <= 400.f; d += 0.37f) snapped &= OnGrid(Snap(d));
    Check(snapped, "any heading snaps onto the grid");

    // Following the slope: on the grid, steady, never past 30 degrees.
    Check(FollowSlope(0, 3.f) == 0, "a 3 degree slope stays flat (under halfway + hysteresis)");
    Check(FollowSlope(0, 3.6f) == 5, "3.6 degrees takes the 5 degree step");
    Check(FollowSlope(5, 2.f) == 5 && FollowSlope(5, 1.4f) == 0, "it steps back only once clearly nearer");
    Check(FollowSlope(0, 60.f) == kMaxSlope && FollowSlope(0, -60.f) == -kMaxSlope, "walls and cliffs stop at 30 degrees");
    bool slopes = true;
    int s = 0;
    for (float raw = -45.f; raw <= 45.f; raw += 0.13f) slopes &= OnGrid(s = FollowSlope(s, raw));
    for (float raw = 45.f; raw >= -45.f; raw -= 0.29f) slopes &= OnGrid(s = FollowSlope(s, raw));
    Check(slopes, "the followed slope is always on the grid");
    // Player tilt + followed slope = what the object gets: still on the grid.
    bool sum = true;
    for (int tilt = -180; tilt <= 180; tilt += 5) {
        for (int slope = -30; slope <= 30; slope += 5) sum &= OnGrid(Wrap(tilt + slope));
    }
    Check(sum, "player tilt plus followed slope stays on the grid");

    // Slope from a ground grid.
    Grid g;
    g.spanForward = 2.f;
    g.spanRight = 1.f;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            g.h[r][c] = 0.2f * (r - 1) * 2.f; // rises 0.2 m per metre forward
            g.found[r][c] = true;
        }
    }
    float pitch, roll;
    SlopeOf(g, pitch, roll);
    Check(Near(pitch, 11.31f, 0.05f) && Near(roll, 0.f), "a hill rising ahead pitches the front up");
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) g.h[r][c] = 0.1f * (c - 1);
    }
    SlopeOf(g, pitch, roll);
    Check(Near(pitch, 0.f) && Near(roll, -5.71f, 0.05f), "ground rising to the right rolls the right side up");
    g.h[0][2] += 0.15f; // a curb under one corner
    SlopeOf(g, pitch, roll);
    Check(Near(pitch, 0.f) && Near(roll, -5.71f, 0.05f), "a curb under one corner doesn't tilt it");

    // Cramming.
    float rest = 0.f;
    Check(Rest({1.f, 1.f, 1.f, 1.f}, {}, rest) && Near(rest, 1.f), "flat ground: rests on it");
    Check(Rest({1.f, 1.1f, 1.05f, 1.f}, {}, rest) && Near(rest, 1.f), "bumpy ground: crammed to the lowest point, no gap");
    Check(Rest({0.4f, 1.f, 1.f, 1.f, 1.f}, {}, rest) && Near(rest, 1.f - kBury), "a drop under one end sinks it no more than 30 cm");
    Check(Rest({1.f, 1.f, NAN, NAN}, {1.7f, 1.7f, 1.7f, 1.7f}, rest) && Near(rest, 1.7f), "a dropped object under it holds it up");
    Check(!Rest({NAN, NAN}, {NAN}, rest), "nothing under it: no rest");

    // Contacts: a flat base all touches; a tilted one on its low end.
    auto flat = Contacts({0.f, 0.f, 0.01f, 0.02f});
    Check(flat[0] && flat[1] && flat[2] && flat[3], "a flat base touches with all of it");
    auto tilted = Contacts({0.f, 0.3f, 0.6f, 0.02f});
    Check(tilted[0] && !tilted[1] && !tilted[2] && tilted[3], "a tilted one touches with its low end");

    std::printf(failures ? "%d failed\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
