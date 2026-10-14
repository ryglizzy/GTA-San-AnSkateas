/* Stance (SanAnskateas, user 2026-10-12: a Regular / Goofy setting, Regular
 * by default): Skate 3's "Regular stance leads with the left foot, goofy
 * leads with the right." Sets each stance before getting on (sk_set_stance
 * then sk_activate), pushes off, and checks which foot is nearer the board's
 * nose (Skate skater space: +Z is the way the board rolls). Also checks a
 * change back. Usage: stance.exe <assets> */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "../include/skate_ffi.h"

static float floor_tris[18] = {-2000, -2000, 0, 2000, -2000, 0, 2000, 2000, 0, -2000, -2000, 0, 2000, 2000, 0, -2000, 2000, 0};
static float bones[256 * 16];

static int find(SkSession* s, int n, const char* want) {
    int i;
    for (i = 0; i < n; i++) {
        const char* name = sk_bone_name(s, (unsigned)i);
        char low[64];
        int k;
        if (!name) continue;
        for (k = 0; name[k] && k < 63; k++) low[k] = (char)tolower((unsigned char)name[k]);
        low[k] = 0;
        if (strcmp(low, want) == 0) return i;
    }
    return -1;
}

/* +1: the left foot leads, -1: the right, 0: unknown. */
static int lead(SkSession* s, int goofy) {
    float spawn[3] = {0, 0, 0.1f};
    SkControls c;
    int i, n, l, r;
    float lz, rz;
    if (sk_set_stance(s, goofy) != 0 || sk_activate(s, spawn, 0.f) != 0) {
        printf("start: %s\n", sk_last_error());
        return 0;
    }
    for (i = 0; i < 150; i++) {
        memset(&c, 0, sizeof c);
        if (i % 40 < 4) c.buttons = 0x1000; /* push */
        if (sk_step(s, &c) < 0) return 0;
    }
    n = sk_get_bones(s, bones, 256);
    l = find(s, n, "leftfoot"), r = find(s, n, "rightfoot");
    if (l < 0 || r < 0) {
        printf("no foot bones\n");
        return 0;
    }
    for (i = 0; i < n; i++) { /* the feet and the board's own bones, where they are */
        const char* name = sk_bone_name(s, (unsigned)i);
        char low[64];
        int k;
        for (k = 0; name && name[k] && k < 63; k++) low[k] = (char)tolower((unsigned char)name[k]);
        low[k] = 0;
        if (i == l || i == r || strstr(low, "board") || strstr(low, "deck") || strstr(low, "truck") || strstr(low, "toe") || strcmp(low, "hips") == 0)
            printf("    %-24s %7.3f %7.3f %7.3f\n", name, bones[i * 16 + 12], bones[i * 16 + 13], bones[i * 16 + 14]);
    }
    {   /* along the board, back truck to front truck (the board turns round with the stance) */
        int f = find(s, n, "truck_front"), b = find(s, n, "truck_back"), k;
        float axis[3], len = 0.f;
        if (f < 0 || b < 0) {
            printf("no truck bones\n");
            return 0;
        }
        for (k = 0; k < 3; k++) axis[k] = bones[f * 16 + 12 + k] - bones[b * 16 + 12 + k], len += axis[k] * axis[k];
        lz = rz = 0.f;
        for (k = 0; k < 3; k++) lz += bones[l * 16 + 12 + k] * axis[k], rz += bones[r * 16 + 12 + k] * axis[k];
    }
    printf("%s: left foot %.3f, right foot %.3f along the board toward its front truck: %s foot leads\n", goofy ? "goofy  " : "regular", lz, rz,
           lz > rz ? "LEFT" : "RIGHT");
    {   /* which way the pushes took him: activated facing yaw 0 = host +X */
        SkPose p;
        if (sk_get_pose(s, &p) == 0)
            printf("%s: rolling %.2f %.2f m/s (host x, y) after getting on facing +x: %s\n", goofy ? "goofy  " : "regular", p.velocity[0], p.velocity[1],
                   p.velocity[0] > 0.f ? "FORWARD" : "BACKWARD");
    }
    return lz > rz ? 1 : -1;
}

int main(int argc, char** argv) {
    SkSession* s;
    int bad = 0;
    if (argc < 2) return 2;
    s = sk_session_new(argv[1], floor_tris, 2, NULL, NULL, 0, 1.0f);
    if (!s) {
        printf("session: %s\n", sk_last_error());
        return 1;
    }
    bad += lead(s, 0) != 1;  /* regular: left foot forward */
    bad += lead(s, 1) != -1; /* goofy: right foot forward */
    bad += lead(s, 0) != 1;  /* and back */
    sk_session_free(s);
    printf(bad ? "stance: %d FAILED\n" : "stance: all passed\n", bad);
    return bad ? 1 : 0;
}
