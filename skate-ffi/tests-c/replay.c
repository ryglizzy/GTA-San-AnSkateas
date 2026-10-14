/* Replays (SanAnskateas, user 2026-10-12: Skate 3's replay cameras, 30 s):
 * rides 40 s on a flat floor (pushes, kickflips, carving, then a car-hit
 * bail for the WipeOut shot), then checks the recording holds the last 30 s
 * and films it with each camera: 0 the gameplay camera as it was, 1-4 Skate
 * 3's replay01..04 graphs. Per camera: how long it took, every frame finite,
 * how far from the skater and how far off him it looks, and its spot round
 * him (behind/side/above) every 4 s. Usage: replay.exe <assets> */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "../include/skate_ffi.h"

static float floor_tris[18] = {-2000, -2000, 0, 2000, -2000, 0, 2000, 2000, 0, -2000, -2000, 0, 2000, 2000, 0, -2000, 2000, 0};

#define TICKS 2400 /* 40 s at 60 */
static struct { unsigned long long tick; float pos[3], fwd[3]; char state[32]; } g_rec[TICKS + 8];

static double now_ms(void) {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000.0 / f.QuadPart;
}

int main(int argc, char** argv) {
    SkSession* s;
    SkControls c;
    SkPose p;
    float spawn[3] = {0, 0, 0.1f};
    unsigned long long first = 0;
    unsigned int span = 0;
    int i, cam, bad = 0, n = 0;
    SkReplayCamera* frames;
    if (argc < 2) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
    s = sk_session_new(argv[1], floor_tris, 2, NULL, NULL, 0, 1.0f);
    if (!s || sk_activate(s, spawn, 0.f) != 0) {
        printf("start: %s\n", sk_last_error());
        return 1;
    }
    for (i = 0; i < TICKS; i++) {
        int t = i % 600; /* a 10 s routine, four times */
        memset(&c, 0, sizeof(c));
        if (t < 180 && t % 40 < 4) c.buttons = 0x1000;                   /* push up to speed */
        if (t >= 220 && t < 230) c.right[1] = -32767;                    /* crouch */
        else if (t >= 230 && t < 234) { c.right[1] = 32767; c.right[0] = -20000; } /* kickflip */
        if (t >= 300 && t < 420) c.left[0] = (short)(t < 360 ? 20000 : -20000); /* carve */
        if (t >= 440 && t < 450) c.right[1] = -32767;                    /* crouch */
        else if (t >= 450 && t < 454) c.right[1] = 32767;                /* ollie */
        if (i == TICKS - 300) { /* a car-hit bail near the end: Skate's WipeOut shot */
            float knock[3] = {7.f, 0.f, 5.f};
            sk_knock(s, knock, NULL, 0.f, NULL);
        }
        if (sk_step(s, &c) < 0) {
            printf("step %d: %s\n", i, sk_last_error());
            return 1;
        }
        if (sk_get_pose(s, &p) == 0) {
            g_rec[n].tick = p.tick;
            g_rec[n].pos[0] = p.root[12], g_rec[n].pos[1] = p.root[13], g_rec[n].pos[2] = p.root[14];
            g_rec[n].fwd[0] = -p.root[4], g_rec[n].fwd[1] = -p.root[5], g_rec[n].fwd[2] = 0.f;
            strncpy(g_rec[n].state, sk_state(s), sizeof g_rec[n].state - 1);
            n++;
        }
    }
    {   /* the board posed from its recorded joints matches sk_board_pose */
        SkBoardSurface surf[8];
        static float joints[64 * 16];
        int ns, nj, nv = 0, k;
        printf("ride done (%d poses)\n", n);
        ns = sk_board_mesh(s, surf, 8);
        printf("board mesh: %d surfaces\n", ns);
        nj = sk_board_joints(s, joints, 64);
        printf("board joints: %d\n", nj);
        for (k = 0; k < ns && k < 8; k++) nv = surf[k].first_vertex + surf[k].vertex_count > (unsigned)nv ? surf[k].first_vertex + surf[k].vertex_count : nv;
        float* a = (float*)malloc(sizeof(float) * 6 * nv);
        float* b = (float*)malloc(sizeof(float) * 6 * nv);
        int va = sk_board_pose(s, a, nv), vb = sk_board_pose_joints(s, joints, nj, b, nv);
        double most = 0, mostn = 0;
        for (k = 0; va == vb && k < va * 6; k++) {
            double d = fabs(a[k] - b[k]);
            if (k % 6 < 3) most = d > most ? d : most;
            else mostn = d > mostn ? d : mostn;
        }
        printf("board: %d joints, %d/%d vertices; from joints off by %.6f m at most (normals %.6f)\n", nj, va, vb, most, mostn);
        if (nj <= 0 || va <= 0 || va != vb || most > 1e-4 || mostn > 1e-3) printf("FAIL: board from joints\n"), bad++;
        free(a), free(b);
    }
    if (sk_replay_span(s, &first, &span) != 0) {
        printf("span: %s\n", sk_last_error());
        return 1;
    }
    printf("recording: %u ticks from tick %llu (last pose tick %llu; %.1f s at %.4f s a tick)\n", span, first, g_rec[n - 1].tick,
           span * sk_period(s), sk_period(s));
    if (span < 1790 || span > 1810) printf("FAIL: expected ~1801 ticks (30 s)\n"), bad++;
    frames = (SkReplayCamera*)malloc(sizeof(SkReplayCamera) * (span + 8));
    for (cam = 0; cam <= 4; cam++) {
        double t0 = now_ms();
        int got = sk_replay_cameras(s, cam, frames, span + 8), k, finite = 1, matched = 0;
        double ms = now_ms() - t0, dmin = 1e9, dmax = 0, dsum = 0, offmax = 0, offsum = 0;
        if (got < 0) {
            printf("camera %d: FAILED: %s\n", cam, sk_last_error());
            bad++;
            continue;
        }
        for (k = 0; k < got; k++) {
            const SkReplayCamera* f = &frames[k];
            int j;
            float d[3], len, dot, fl;
            for (j = 0; j < 3; j++) finite &= isfinite(f->position[j]) && isfinite(f->forward[j]) && isfinite(f->up[j]);
            finite &= isfinite(f->fov) && f->fov > 1.f && f->fov < 170.f;
            /* the skater's pose that tick */
            for (j = 0; j < n && g_rec[j].tick != f->tick; j++) {}
            if (j == n) continue;
            matched++;
            for (int a = 0; a < 3; a++) d[a] = g_rec[j].pos[a] + (a == 2 ? 1.0f : 0.f) - f->position[a];
            len = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            fl = sqrtf(f->forward[0] * f->forward[0] + f->forward[1] * f->forward[1] + f->forward[2] * f->forward[2]);
            dot = len > 1e-3f && fl > 1e-3f ? (d[0] * f->forward[0] + d[1] * f->forward[1] + d[2] * f->forward[2]) / (len * fl) : 1.f;
            double off = acos(dot > 1.f ? 1.f : dot < -1.f ? -1.f : dot) * 57.2958;
            dmin = len < dmin ? len : dmin, dmax = len > dmax ? len : dmax, dsum += len;
            offmax = off > offmax ? off : offmax, offsum += off;
        }
        printf("camera %d: %d frames in %.0f ms, %s, %d on recorded poses; %.1f-%.1f m from him (mean %.1f), looks %.0f deg off him on average (most %.0f)\n",
               cam, got, ms, finite ? "all finite" : "NOT FINITE", matched, dmin, dmax, matched ? dsum / matched : 0, matched ? offsum / matched : 0, offmax);
        if (!finite || got != (int)span || matched < got - 2) bad++;
        for (k = 0; k < got; k += 240) { /* where it stands round him every 4 s */
            const SkReplayCamera* f = &frames[k];
            int j;
            for (j = 0; j < n && g_rec[j].tick != f->tick; j++) {}
            if (j == n) continue;
            float rx = f->position[0] - g_rec[j].pos[0], ry = f->position[1] - g_rec[j].pos[1], rz = f->position[2] - g_rec[j].pos[2];
            float along = rx * g_rec[j].fwd[0] + ry * g_rec[j].fwd[1];
            float side = rx * -g_rec[j].fwd[1] + ry * g_rec[j].fwd[0]; /* + his left */
            printf("    tick %llu %-16s camera %+5.1f ahead %+5.1f left %+5.1f up, fov %.0f\n", f->tick, g_rec[j].state, along, side, rz, f->fov);
        }
    }
    {   /* a second call gives the same frames (each run starts afresh) */
        SkReplayCamera* again = (SkReplayCamera*)malloc(sizeof(SkReplayCamera) * (span + 8));
        int a = sk_replay_cameras(s, 1, frames, span + 8), b = sk_replay_cameras(s, 1, again, span + 8);
        int same = a == b && a > 0 && memcmp(frames, again, sizeof(SkReplayCamera) * a) == 0;
        printf("camera 1 twice: %s\n", same ? "identical" : "DIFFERENT");
        bad += !same;
        free(again);
    }
    sk_replay_clear(s);
    sk_replay_span(s, &first, &span);
    printf("after clear: %u ticks\n", span);
    bad += span != 0;
    free(frames);
    sk_session_free(s);
    printf(bad ? "replay: %d FAILED\n" : "replay: all passed\n", bad);
    return bad ? 1 : 0;
}
