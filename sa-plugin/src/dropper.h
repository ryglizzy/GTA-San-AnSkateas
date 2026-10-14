// The object dropper's objects in GTA: Skate 3's ramps, rails and ledges
// (made by Setup's skate-objects.exe into SanAnskateas\skate-objects) as real
// GTA objects, locked in place, plus the same objects in Skate's world
// (sk_objects_set). Nothing goes into GTA's save; with SAVE PLACED OBJECTS
// on, the host keeps them in its own file beside each save (Saved/Restore).
//
// Models are built in memory the first time a kind is placed, in a free model
// slot (nothing is added to Mod Loader or any IMG): an RpAtomic from the
// .skom (Skate's normals, no prelighting, so GTA lights it like a car or a
// ped: time of day and weather), textures decoded from the .dds files, and a
// GTA collision model from Skate's own collision (sk_objects_triangles). One
// model reference is held for good: GTA removes unreferenced models
// (CStreaming::RemoveAllUnusedModels) and these can't be streamed back in.
//
// "Traffic object collision" off (the default): the objects' GTA collision
// is only on while CJ is on foot near one or the vehicle he drives is
// coming close, so traffic and pedestrians pass through them.
// Skating always uses Skate's collision.
#pragma once

#include "plugin.h"
#include "CAtomicModelInfo.h"
#include "CColModel.h"
#include "CGame.h"
#include "CModelInfo.h"
#include "CObject.h"
#include "CPools.h"
#include "CStreaming.h"
#include "CTxdStore.h"
#include "CVisibilityPlugins.h"
#include "CWorld.h"
#include "dxt.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace dropper {

constexpr int kMaxObjects = 30;          // placed at once
constexpr float kClearDistance = 1500.f; // all cleared when CJ is this far from every one (m)
constexpr float kNearCJ = 4.f;           // traffic collision off: collision on while CJ on foot is this close (m)
constexpr float kVehicleNear = 10.f;     // ...or the vehicle he drives is this close (m, plus its size)...
constexpr float kVehicleAhead = 1.5f;    // ...or this many seconds away at its speed

using LogFn = void (*)(const char*, ...);

struct Kind {
    std::string group, name, label, ground; // ground: wood, metal or conc
    bool lie = false;                       // modelled standing, placed lying down
    float lo[3] = {}, hi[3] = {};           // model bounds in host axes (m)
    int model = -1;                         // GTA model index once built, -2 = failed
    std::vector<float> tris;                // its collision, model space (9 floats each), once built
    std::vector<CVector> base;              // BasePoints, model space
    bool baseFromTris = false;
};

// A rigid transform as columns: model space (host axes) -> world.
struct Basis {
    CVector right{1.f, 0.f, 0.f}, forward{0.f, 1.f, 0.f}, up{0.f, 0.f, 1.f}, pos{0.f, 0.f, 0.f};
    CVector Turn(const CVector& v) const { return right * v.x + forward * v.y + up * v.z; }
    CVector Apply(const CVector& v) const { return pos + Turn(v); }
    Basis Then(const Basis& inner) const { // this * inner
        Basis b;
        b.right = Turn(inner.right);
        b.forward = Turn(inner.forward);
        b.up = Turn(inner.up);
        b.pos = Apply(inner.pos);
        return b;
    }
};

struct Placed {
    int kind;
    CObject* object;
    int ref;      // object pool handle, to notice the game deleting it
    Basis basis;  // model space -> world
    int area = 0; // GTA's area (interior) it was placed in
};

// Skate's model axes (Y up) -> GTA's (Z up), as skate_ffi maps them.
inline void ToHost(const float s[3], float h[3]) {
    h[0] = s[0];
    h[1] = -s[2];
    h[2] = s[1];
}

inline bool ReadFile(const std::wstring& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

inline uint32_t Le32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

class Dropper {
public:
    std::vector<Kind> kinds;
    std::vector<Placed> placed;
    bool trafficBumps = false;

    // Reads objects.txt and every model's bounds. False if there are none.
    bool Load(const std::wstring& dir, LogFn log) {
        dir_ = dir;
        log_ = log;
        std::ifstream f(dir + L"\\objects.txt");
        std::string line;
        while (std::getline(f, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            std::vector<std::string> c;
            for (size_t at = 0;;) {
                size_t tab = line.find('\t', at);
                c.push_back(line.substr(at, tab - at));
                if (tab == std::string::npos) break;
                at = tab + 1;
            }
            if (c.size() < 3) continue;
            Kind k;
            k.group = c[0];
            k.name = c[1];
            k.label = c[2];
            std::string flags = c.size() > 3 ? c[3] : "";
            k.ground = flags.substr(0, flags.find(','));
            k.lie = (',' + flags + ',').find(",lie,") != std::string::npos;
            std::vector<uint8_t> mesh;
            if (!ReadFile(MeshPath(k), mesh) || mesh.size() < 36 || memcmp(mesh.data(), "SKOM", 4) != 0) {
                log_("Dropper: %s has no model", k.name.c_str());
                continue;
            }
            float lo[3], hi[3], a[3], b[3];
            memcpy(lo, &mesh[12], 12);
            memcpy(hi, &mesh[24], 12);
            ToHost(lo, a);
            ToHost(hi, b);
            for (int i = 0; i < 3; i++) {
                k.lo[i] = std::fmin(a[i], b[i]);
                k.hi[i] = std::fmax(a[i], b[i]);
            }
            kinds.push_back(k);
        }
        if (!kinds.empty()) log_("Dropper: %zu objects ready", kinds.size());
        return !kinds.empty();
    }

    bool IsOurModel(int model) const {
        for (const Kind& k : kinds) {
            if (k.model == model) return true;
        }
        return false;
    }

    // A new engine session (start, Ctrl + J): give it the objects again.
    void SyncSession(const SkateApi& api, SkSession* session) {
        if (session == session_) return;
        session_ = session;
        loadedInEngine_ = false;
        if (!session || kinds.empty()) return;
        std::string dir = Narrow(dir_);
        if (api.objects_load(session, dir.c_str()) != static_cast<int>(kinds.size())) {
            log_("Dropper: the engine couldn't load the objects: %s", api.last_error());
            return;
        }
        loadedInEngine_ = true;
        SendToEngine(api);
    }

    bool Ready() const { return loadedInEngine_; }
    bool Full() const { return static_cast<int>(placed.size()) >= kMaxObjects; }

    // Where a kind stands on `ground`: its footprint's middle on its base
    // (Ref) there, turned by yaw about up, then pitch about its right and
    // roll about its forward (degrees).
    Basis Pose(int kind, const CVector& ground, float yawDeg, float pitchDeg, float rollDeg) const {
        const Kind& k = kinds[kind];
        Basis r = Rotation(yawDeg, pitchDeg, rollDeg);
        Basis b = r.Then(Lie(k));
        b.pos = ground - r.Turn(Ref(k));
        return b;
    }

    // "Stand space": model space turned by the lie (pipes are modelled
    // standing and placed lying down).
    static Basis Lie(const Kind& k) { return k.lie ? Rotation(0.f, 90.f, 0.f) : Basis{}; }

    // A kind's box in stand space.
    static void StandBox(const Kind& k, CVector& lo, CVector& hi) {
        Basis lie = Lie(k);
        lo = CVector(1e9f, 1e9f, 1e9f);
        hi = CVector(-1e9f, -1e9f, -1e9f);
        for (int i = 0; i < 8; i++) {
            CVector c = lie.Turn(Corner(k, i));
            lo = CVector(std::fmin(lo.x, c.x), std::fmin(lo.y, c.y), std::fmin(lo.z, c.z));
            hi = CVector(std::fmax(hi.x, c.x), std::fmax(hi.y, c.y), std::fmax(hi.z, c.z));
        }
    }

    // The point (stand space) that goes on the ground point: its footprint's
    // middle, on its base. Skate's objects stand on their origin's plane
    // (ramp lips dip a few cm below it, into the ground, as made); lying
    // ones on their lowest point.
    static CVector Ref(const Kind& k) {
        CVector lo, hi;
        StandBox(k, lo, hi);
        return CVector(0.5f * (lo.x + hi.x), 0.5f * (lo.y + hi.y), k.lie ? lo.z : 0.f);
    }

    // Up to 16 points of a kind's base (model space), spread over its
    // footprint: what has to meet the ground. From its collision once the
    // model is made (Prepare), else its box's bottom.
    const std::vector<CVector>& BasePoints(int kind) {
        Kind& k = kinds[kind];
        if (!k.base.empty() && (k.baseFromTris || k.tris.empty())) return k.base;
        k.base.clear();
        CVector lo, hi;
        StandBox(k, lo, hi);
        float baseZ = Ref(k).z;
        if (!k.tris.empty()) {
            // Vertices on the base: from 1 cm under it (not the ramp lips
            // made to dip under it) to 5 cm over it; failing those, the
            // lowest 5 cm. Kept: the one furthest out in each cell of a 4 x 4
            // grid over the footprint.
            Basis lie = Lie(k);
            std::vector<CVector> on, low;
            float lowest = 1e9f;
            for (size_t i = 0; i + 3 <= k.tris.size(); i += 3) lowest = std::fmin(lowest, lie.Turn(CVector(k.tris[i], k.tris[i + 1], k.tris[i + 2])).z);
            for (size_t i = 0; i + 3 <= k.tris.size(); i += 3) {
                CVector v = lie.Turn(CVector(k.tris[i], k.tris[i + 1], k.tris[i + 2]));
                if (v.z >= baseZ - 0.01f && v.z <= baseZ + 0.05f) on.push_back(v);
                if (v.z <= lowest + 0.05f) low.push_back(v);
            }
            const std::vector<CVector>& pick = on.empty() ? low : on;
            CVector mid((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, 0.f);
            CVector best[16];
            float spread[16];
            for (float& f : spread) f = -1.f;
            for (const CVector& v : pick) {
                int cx = std::clamp(static_cast<int>((v.x - lo.x) / std::fmax(hi.x - lo.x, 1e-3f) * 4.f), 0, 3);
                int cy = std::clamp(static_cast<int>((v.y - lo.y) / std::fmax(hi.y - lo.y, 1e-3f) * 4.f), 0, 3);
                float d = (v.x - mid.x) * (v.x - mid.x) + (v.y - mid.y) * (v.y - mid.y);
                if (d > spread[cy * 4 + cx]) spread[cy * 4 + cx] = d, best[cy * 4 + cx] = v;
            }
            for (int c = 0; c < 16; c++) {
                if (spread[c] >= 0.f) k.base.push_back(Unlie(k, CVector(best[c].x, best[c].y, std::fmax(best[c].z, baseZ))));
            }
            k.baseFromTris = !k.base.empty();
        }
        if (k.base.empty()) {
            for (int i = 0; i < 9; i++) {
                float fx = (i % 3) * 0.5f, fy = (i / 3) * 0.5f;
                k.base.push_back(Unlie(k, CVector(lo.x + (hi.x - lo.x) * fx, lo.y + (hi.y - lo.y) * fy, baseZ)));
            }
        }
        return k.base;
    }

    // Stand space back to model space (Pose's basis takes model space).
    static CVector Unlie(const Kind& k, const CVector& v) {
        Basis l = Lie(k);
        auto dot = [](const CVector& a, const CVector& b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
        return CVector(dot(l.right, v), dot(l.forward, v), dot(l.up, v));
    }

    // Makes a kind's GTA model now if it isn't made yet (its collision gives
    // BasePoints). False if it can't be made.
    bool Prepare(const SkateApi& api, int kind) {
        if (kind < 0 || kind >= static_cast<int>(kinds.size()) || !loadedInEngine_) return false;
        Kind& k = kinds[kind];
        if (k.model == -1) k.model = BuildModel(api, kind);
        return k.model >= 0;
    }

    // A kind's bounding box corner i (0-7) in model space.
    static CVector Corner(const Kind& k, int i) {
        return CVector(i & 1 ? k.hi[0] : k.lo[0], i & 2 ? k.hi[1] : k.lo[1], i & 4 ? k.hi[2] : k.lo[2]);
    }

    bool Place(const SkateApi& api, int kind, const CVector& ground, float yawDeg, float pitchDeg, float rollDeg) {
        if (kind < 0 || kind >= static_cast<int>(kinds.size())) return false;
        return Place(api, kind, Pose(kind, ground, yawDeg, pitchDeg, rollDeg));
    }

    // Places a kind at a pose. False when full or it can't be made.
    bool Place(const SkateApi& api, int kind, const Basis& b) {
        if (!Add(api, kind, b, CGame::currArea)) return false;
        log_("Dropper: placed %s at %.2f %.2f %.2f (%d of %d)", kinds[kind].label.c_str(), b.pos.x, b.pos.y, b.pos.z,
             static_cast<int>(placed.size()), kMaxObjects);
        SendToEngine(api);
        return true;
    }

    // ---- Kept with the game's saves (SAVE PLACED OBJECTS, user 2026-10-13,
    // off by default). The host writes Saved() into a file beside each save
    // and gives it back to Restore() when that save is loaded.
    bool keep = false; // the setting: placed objects also stay when CJ goes far away

    // GTA's own save must never hold our objects (to GTA they're mission
    // objects, which its save keeps, by model number: a model that only
    // exists once we've built it): out of the world while it saves...
    void HideForSave() {
        HidePreview();
        for (Placed& p : placed) {
            if (CPools::GetObject(p.ref) == p.object) p.area = p.object->m_nAreaCode;
            Destroy(p);
        }
    }

    // ...and back after it, where they were (Skate's world never changed).
    void ShowAfterSave(const SkateApi& api) {
        size_t before = placed.size();
        for (size_t i = 0; i < placed.size();) {
            Placed& p = placed[i];
            CObject* o = p.object ? nullptr : Spawn(api, p.kind, p.basis);
            if (!o) {
                if (!p.object) placed.erase(placed.begin() + i);
                else i++;
                continue;
            }
            o->m_nAreaCode = static_cast<unsigned char>(p.area);
            o->bUsesCollision = trafficBumps;
            p.object = o, p.ref = CPools::GetObjectRef(o);
            i++;
        }
        if (placed.size() != before) {
            log_("Dropper: %zu objects couldn't be put back after the save", before - placed.size());
            SendToEngine(api);
        }
    }

    // A new game or a loaded save: GTA has deleted every mission object
    // (CWorld::ClearForRestart), ours too. Forgotten, never touched again.
    // A save made before HideForSave existed can hold some (GTA rebuilt them
    // from it, models of ours made earlier this session): deleted.
    void Forget(const SkateApi& api) {
        preview_ = Placed{-1, nullptr, 0, {}};
        int strays = 0;
        for (int i = 0; CPools::ms_pObjectPool && i < CPools::ms_pObjectPool->m_nSize; i++) {
            CObject* o = CPools::ms_pObjectPool->GetAt(i);
            if (!o || !IsOurModel(o->m_nModelIndex)) continue;
            CWorld::Remove(o);
            delete o;
            strays++;
        }
        if (strays) log_("Dropper: %d objects of ours were in GTA's own save: deleted", strays);
        if (placed.empty()) return;
        log_("Dropper: %zu placed objects went with the old game", placed.size());
        placed.clear();
        SendToEngine(api);
    }

    // The placed objects as text: one per line, the kind's name, its area
    // and its pose's 12 numbers (right, forward, up, position).
    std::string Saved() const {
        std::string out;
        char line[512];
        for (const Placed& p : placed) {
            int area = CPools::GetObject(p.ref) == p.object && p.object ? p.object->m_nAreaCode : p.area;
            const Basis& b = p.basis;
            snprintf(line, sizeof line, "%s\t%d\t%.6f %.6f %.6f\t%.6f %.6f %.6f\t%.6f %.6f %.6f\t%.4f %.4f %.4f\n", kinds[p.kind].name.c_str(), area,
                     b.right.x, b.right.y, b.right.z, b.forward.x, b.forward.y, b.forward.z, b.up.x, b.up.y, b.up.z, b.pos.x, b.pos.y, b.pos.z);
            out += line;
        }
        return out;
    }

    // Places the objects in Saved()'s text (after any already placed, up to
    // the most at once). How many; lines it can't use are logged and skipped.
    int Restore(const SkateApi& api, const std::string& text) {
        int added = 0;
        size_t at = 0;
        while (at < text.size()) {
            size_t end = text.find('\n', at);
            std::string line = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
            at = end == std::string::npos ? text.size() : end + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            char name[128] = {};
            int area = 0;
            float v[12];
            if (sscanf_s(line.c_str(), "%127[^\t]\t%d\t%f %f %f\t%f %f %f\t%f %f %f\t%f %f %f", name, static_cast<unsigned>(sizeof name), &area, &v[0], &v[1],
                         &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11]) != 14) {
                log_("Dropper: a saved line it can't read: %s", line.c_str());
                continue;
            }
            bool finite = true;
            for (float f : v) finite = finite && std::isfinite(f);
            int kind = -1;
            for (size_t i = 0; i < kinds.size(); i++) {
                if (kinds[i].name == name) kind = static_cast<int>(i);
            }
            if (kind < 0 || !finite) {
                log_("Dropper: a saved object it doesn't have (%s): skipped", name);
                continue;
            }
            if (Full()) {
                log_("Dropper: full (%d objects): the rest of the saved ones skipped", kMaxObjects);
                break;
            }
            Basis b;
            b.right = CVector(v[0], v[1], v[2]), b.forward = CVector(v[3], v[4], v[5]), b.up = CVector(v[6], v[7], v[8]), b.pos = CVector(v[9], v[10], v[11]);
            if (Add(api, kind, b, area)) added++;
        }
        if (added) SendToEngine(api);
        return added;
    }

    // The menu's preview: the kind at the pose, with no collision and not in
    // Skate's world. Moved in place while the kind stays the same.
    void ShowPreview(const SkateApi& api, int kind, const Basis& b) {
        if (preview_.object && (preview_.kind != kind || CPools::GetObject(preview_.ref) != preview_.object)) HidePreview();
        if (!preview_.object) {
            if (!loadedInEngine_ || kind < 0 || kind >= static_cast<int>(kinds.size())) return;
            CObject* o = Spawn(api, kind, b);
            if (!o) return;
            o->bUsesCollision = false;
            preview_ = {kind, o, CPools::GetObjectRef(o), b};
            return;
        }
        preview_.basis = b;
        SetPose(preview_.object, b);
    }

    void HidePreview() {
        if (preview_.object) Destroy(preview_);
        preview_ = Placed{-1, nullptr, 0, {}};
    }

    // The highest point of a placed object's collision straight below (x, y),
    // from `fromZ` down to `toZ`, or -1e9 if none.
    float SurfaceBelow(float x, float y, float fromZ, float toZ) const {
        float best = -1e9f;
        for (const Placed& p : placed) {
            if (Distance2d(p, CVector(x, y, 0.f)) > Radius(p) + 0.5f) continue;
            const std::vector<float>& t = kinds[p.kind].tris;
            for (size_t i = 0; i + 9 <= t.size(); i += 9) {
                CVector a = p.basis.Apply(CVector(t[i], t[i + 1], t[i + 2])), b = p.basis.Apply(CVector(t[i + 3], t[i + 4], t[i + 5])),
                        c = p.basis.Apply(CVector(t[i + 6], t[i + 7], t[i + 8]));
                float det = (b.y - c.y) * (a.x - c.x) + (c.x - b.x) * (a.y - c.y);
                if (std::fabs(det) < 1e-8f) continue; // a wall, seen from above
                float wa = ((b.y - c.y) * (x - c.x) + (c.x - b.x) * (y - c.y)) / det;
                float wb = ((c.y - a.y) * (x - c.x) + (a.x - c.x) * (y - c.y)) / det, wc = 1.f - wa - wb;
                if (wa < 0.f || wb < 0.f || wc < 0.f) continue;
                float z = wa * a.z + wb * b.z + wc * c.z;
                if (z <= fromZ && z >= toZ && z > best) best = z;
            }
        }
        return best;
    }

    // True if a kind at pose b cuts into a placed object: an edge of a
    // triangle of one crossing a triangle of the other (faces lying flat on
    // each other don't count).
    bool Overlaps(int kind, const Basis& b) const {
        std::vector<WorldTri> mine = WorldTris(kinds[kind].tris, b);
        if (mine.empty()) return false;
        CVector lo = mine[0].lo, hi = mine[0].hi;
        for (const WorldTri& t : mine) lo = Min(lo, t.lo), hi = Max(hi, t.hi);
        CVector middle = Middle(kind, b);
        for (const Placed& p : placed) {
            if ((Middle(p.kind, p.basis) - middle).Magnitude() > KindRadius(kind) + KindRadius(p.kind)) continue;
            std::vector<WorldTri> theirs = WorldTris(kinds[p.kind].tris, p.basis);
            if (theirs.empty()) continue;
            CVector tlo = theirs[0].lo, thi = theirs[0].hi;
            for (const WorldTri& c : theirs) tlo = Min(tlo, c.lo), thi = Max(thi, c.hi);
            std::vector<const WorldTri*> closeBy;
            for (const WorldTri& a : mine) {
                if (Touch(a.lo, a.hi, tlo, thi)) closeBy.push_back(&a);
            }
            for (const WorldTri& c : theirs) {
                if (!Touch(c.lo, c.hi, lo, hi)) continue;
                for (const WorldTri* a : closeBy) {
                    if (Touch(a->lo, a->hi, c.lo, c.hi) && Cross(*a, c)) return true;
                }
            }
        }
        return false;
    }

    float KindRadius(int kind) const {
        const Kind& k = kinds[kind];
        float dx = k.hi[0] - k.lo[0], dy = k.hi[1] - k.lo[1], dz = k.hi[2] - k.lo[2];
        return 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    // The middle of a kind's box, in world space, at a pose.
    CVector Middle(int kind, const Basis& b) const {
        const Kind& k = kinds[kind];
        return b.Apply(CVector(0.5f * (k.lo[0] + k.hi[0]), 0.5f * (k.lo[1] + k.hi[1]), 0.5f * (k.lo[2] + k.hi[2])));
    }

    // The placed object whose middle is nearest `at` (flat), within `within` m, or -1.
    int Nearest(const CVector& at, float within) const {
        int best = -1;
        float bestD = within;
        for (size_t i = 0; i < placed.size(); i++) {
            float d = Distance2d(placed[i], at);
            if (d < bestD) bestD = d, best = static_cast<int>(i);
        }
        return best;
    }

    void Remove(const SkateApi& api, size_t index) {
        if (index >= placed.size()) return;
        Destroy(placed[index]);
        placed.erase(placed.begin() + index);
        SendToEngine(api);
    }

    void Clear(const SkateApi& api, const char* why) {
        if (placed.empty()) return;
        for (Placed& p : placed) Destroy(p);
        log_("Dropper: cleared %zu objects (%s)", placed.size(), why);
        placed.clear();
        SendToEngine(api);
    }

    // The setting changed: every placed object follows it at once (Update
    // keeps it so each frame). How many objects there are.
    size_t ApplyTrafficCollision() {
        for (Placed& p : placed) {
            if (CPools::GetObject(p.ref) == p.object) p.object->bUsesCollision = trafficBumps;
        }
        return placed.size();
    }

    // Each frame: forget objects the game deleted (loading a save), clear
    // them all once CJ is far from every one, and switch their GTA collision.
    // With traffic object collision off, an object is still solid (for
    // everything near it: GTA has one collision flag per object) while CJ
    // is on foot close to it, or while the vehicle he's driving is within
    // its reach: the vehicle's size plus kVehicleAhead seconds of its speed,
    // at least kVehicleNear metres (3D: a plane overhead doesn't count).
    void Update(const SkateApi& api, const CVector& cj, bool onFoot, CVehicle* driven = nullptr) {
        bool lost = false;
        for (size_t i = placed.size(); i-- > 0;) {
            if (CPools::GetObject(placed[i].ref) != placed[i].object) {
                placed.erase(placed.begin() + i);
                lost = true;
            }
        }
        if (lost) {
            log_("Dropper: the game removed objects; %zu left", placed.size());
            SendToEngine(api);
        }
        if (placed.empty()) return;
        float nearest = 1e9f;
        for (const Placed& p : placed) nearest = std::fmin(nearest, Distance2d(p, cj));
        if (nearest > kClearDistance && !keep) {
            Clear(api, "far away");
            return;
        }
        float reach = 0.f;
        CVector at;
        if (driven) {
            at = driven->GetPosition();
            float speed = driven->m_vecMoveSpeed.Magnitude() * 50.f; // m/s
            reach = std::fmax(kVehicleNear, speed * kVehicleAhead) + driven->GetColModel()->m_boundSphere.m_fRadius;
        }
        for (Placed& p : placed) {
            bool solid = trafficBumps || (onFoot && Distance2d(p, cj) < kNearCJ + Radius(p));
            if (!solid && driven) solid = (Middle(p.kind, p.basis) - at).Magnitude() < reach + Radius(p);
            p.object->bUsesCollision = solid;
        }
    }

    // Placed objects whose bounds (plus `margin`) hold the point.
    template <typename F> void ForNear(const CVector& at, float margin, F&& visit) const {
        for (const Placed& p : placed) {
            if (Distance2d(p, at) < Radius(p) + margin) visit(p.object, kinds[p.kind]);
        }
    }

private:
    std::wstring dir_;
    LogFn log_ = nullptr;
    SkSession* session_ = nullptr;
    bool loadedInEngine_ = false;
    Placed preview_{-1, nullptr, 0, {}};
    int txd_ = -1;
    bool storeLogged_ = false;
    std::unordered_map<std::string, RwTexture*> textures_;

    std::wstring MeshPath(const Kind& k) const { return dir_ + L"\\meshes\\" + std::wstring(k.name.begin(), k.name.end()) + L".skom"; }

    static std::string Narrow(const std::wstring& s) {
        int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string out(n > 0 ? n - 1 : 0, '\0');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, out.data(), n, nullptr, nullptr);
        return out;
    }

    // Rz(yaw) * Rx(pitch) * Ry(roll), as columns (right, forward, up).
    static Basis Rotation(float yawDeg, float pitchDeg, float rollDeg) {
        const float d = 3.14159265f / 180.f;
        float cy = std::cos(yawDeg * d), sy = std::sin(yawDeg * d), cp = std::cos(pitchDeg * d), sp = std::sin(pitchDeg * d),
              cr = std::cos(rollDeg * d), sr = std::sin(rollDeg * d);
        CVector rz[3] = {{cy, sy, 0.f}, {-sy, cy, 0.f}, {0.f, 0.f, 1.f}};
        CVector rx[3] = {{1.f, 0.f, 0.f}, {0.f, cp, sp}, {0.f, -sp, cp}};
        CVector ry[3] = {{cr, 0.f, -sr}, {0.f, 1.f, 0.f}, {sr, 0.f, cr}};
        auto mul = [](const CVector a[3], const CVector b[3], CVector out[3]) {
            for (int c = 0; c < 3; c++) out[c] = a[0] * b[c].x + a[1] * b[c].y + a[2] * b[c].z;
        };
        CVector t[3], r[3];
        mul(rz, rx, t);
        mul(t, ry, r);
        Basis b;
        b.right = r[0];
        b.forward = r[1];
        b.up = r[2];
        return b;
    }

    // Overlaps: triangles in world space with their boxes.
    struct WorldTri {
        CVector v[3], lo, hi;
    };
    static CVector Min(const CVector& a, const CVector& b) { return CVector(std::fmin(a.x, b.x), std::fmin(a.y, b.y), std::fmin(a.z, b.z)); }
    static CVector Max(const CVector& a, const CVector& b) { return CVector(std::fmax(a.x, b.x), std::fmax(a.y, b.y), std::fmax(a.z, b.z)); }
    static bool Touch(const CVector& alo, const CVector& ahi, const CVector& blo, const CVector& bhi) {
        return alo.x <= bhi.x && blo.x <= ahi.x && alo.y <= bhi.y && blo.y <= ahi.y && alo.z <= bhi.z && blo.z <= ahi.z;
    }
    static std::vector<WorldTri> WorldTris(const std::vector<float>& t, const Basis& b) {
        std::vector<WorldTri> out;
        out.reserve(t.size() / 9);
        for (size_t i = 0; i + 9 <= t.size(); i += 9) {
            WorldTri w;
            for (int j = 0; j < 3; j++) w.v[j] = b.Apply(CVector(t[i + 3 * j], t[i + 3 * j + 1], t[i + 3 * j + 2]));
            w.lo = Min(Min(w.v[0], w.v[1]), w.v[2]);
            w.hi = Max(Max(w.v[0], w.v[1]), w.v[2]);
            out.push_back(w);
        }
        return out;
    }
    // The segment p-q through triangle t (Moller-Trumbore); parallel = no.
    static bool SegmentHits(const CVector& p, const CVector& q, const WorldTri& t) {
        auto cross = [](const CVector& a, const CVector& b) { return CVector(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); };
        auto dot = [](const CVector& a, const CVector& b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
        CVector dir = q - p, e1 = t.v[1] - t.v[0], e2 = t.v[2] - t.v[0], h = cross(dir, e2);
        float det = dot(e1, h);
        if (std::fabs(det) < 1e-9f) return false;
        float f = 1.f / det;
        CVector s = p - t.v[0];
        float u = f * dot(s, h);
        if (u < 0.f || u > 1.f) return false;
        CVector qv = cross(s, e1);
        float v = f * dot(dir, qv);
        if (v < 0.f || u + v > 1.f) return false;
        float along = f * dot(e2, qv);
        return along >= 0.f && along <= 1.f;
    }
    static bool Cross(const WorldTri& a, const WorldTri& b) {
        for (int i = 0; i < 3; i++) {
            if (SegmentHits(a.v[i], a.v[(i + 1) % 3], b) || SegmentHits(b.v[i], b.v[(i + 1) % 3], a)) return true;
        }
        return false;
    }

    float Radius(const Placed& p) const {
        const Kind& k = kinds[p.kind];
        float dx = k.hi[0] - k.lo[0], dy = k.hi[1] - k.lo[1], dz = k.hi[2] - k.lo[2];
        return 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    // From the object's middle, flat.
    float Distance2d(const Placed& p, const CVector& at) const {
        const Kind& k = kinds[p.kind];
        CVector mid(0.5f * (k.lo[0] + k.hi[0]), 0.5f * (k.lo[1] + k.hi[1]), 0.5f * (k.lo[2] + k.hi[2]));
        CVector c = p.basis.Apply(mid);
        float dx = c.x - at.x, dy = c.y - at.y;
        return std::sqrt(dx * dx + dy * dy);
    }

    static void SetPose(CObject* o, const Basis& b) {
        CMatrix m;
        m.GetRight() = b.right;
        m.GetForward() = b.forward;
        m.GetUp() = b.up;
        m.GetPosition() = b.pos;
        o->SetMatrix(m);
        o->UpdateRwMatrix();
        o->UpdateRwFrame();
    }

    // One more placed object, in GTA's area `area`. False when full or it can't be made.
    bool Add(const SkateApi& api, int kind, const Basis& b, int area) {
        if (kind < 0 || kind >= static_cast<int>(kinds.size()) || !loadedInEngine_) return false;
        if (Full()) {
            log_("Dropper: full (%d objects)", kMaxObjects);
            return false;
        }
        CObject* o = Spawn(api, kind, b);
        if (!o) return false;
        o->m_nAreaCode = static_cast<unsigned char>(area);
        o->bUsesCollision = trafficBumps;
        placed.push_back({kind, o, CPools::GetObjectRef(o), b, area});
        return true;
    }

    // A GTA object of the kind at the pose (its model made first if needed).
    CObject* Spawn(const SkateApi& api, int kind, const Basis& b) {
        Kind& k = kinds[kind];
        if (k.model == -1) k.model = BuildModel(api, kind);
        if (k.model < 0) return nullptr;
        CObject* o = CObject::Create(k.model);
        if (!o) return nullptr;
        o->m_nObjectType = OBJECT_MISSION; // never treated as a temporary object
        o->m_nAreaCode = static_cast<unsigned char>(CGame::currArea);
        SetPose(o, b);
        CWorld::Add(o);
        return o;
    }

    void Destroy(Placed& p) {
        if (CPools::GetObject(p.ref) == p.object) {
            CWorld::Remove(p.object);
            delete p.object;
        }
        p.object = nullptr;
    }

    void SendToEngine(const SkateApi& api) {
        if (!session_ || !loadedInEngine_) return;
        std::vector<SkObject> list;
        for (const Placed& p : placed) {
            SkObject o{};
            o.kind = static_cast<uint32_t>(p.kind);
            const CVector cols[4] = {p.basis.right, p.basis.forward, p.basis.up, p.basis.pos};
            for (int c = 0; c < 4; c++) {
                o.transform[c * 4 + 0] = cols[c].x;
                o.transform[c * 4 + 1] = cols[c].y;
                o.transform[c * 4 + 2] = cols[c].z;
                o.transform[c * 4 + 3] = c == 3 ? 1.f : 0.f;
            }
            list.push_back(o);
        }
        if (api.objects_set(session_, list.data(), static_cast<uint32_t>(list.size())) < 0) {
            log_("Dropper: the engine refused the objects: %s", api.last_error());
        }
    }

    // ------------------------------------------------------------ models

    // A model index nobody uses: no model info and nothing in the IMGs.
    static int FreeModel() {
        for (int id = 19999; id >= 15000; id--) {
            if (CModelInfo::ms_modelInfoPtrs[id]) continue;
            const CStreamingInfo& s = CStreaming::ms_aInfoForModel[id];
            if (s.m_nCdSize == 0 && s.m_nLoadState == LOADSTATE_NOT_LOADED) return id;
        }
        return -1;
    }

    // Our texture dictionary slot, made once and kept for good like the models.
    void EnsureTxd() {
        if (txd_ >= 0) return;
        txd_ = CTxdStore::AddTxdSlot("skatedrop");
        CTxdStore::Create(txd_);
        CTxdStore::AddRef(txd_);
    }

    // A texture, made once per (id, alpha, ground) and kept: the name tells
    // the board's sounds the material ("skate_wood_..."; see GroundFromTexture).
    RwTexture* Texture(const std::string& id, bool alpha, const std::string& ground) {
        std::string name = "skate_" + ground + "_" + id;
        std::string key = name + (alpha ? "_a" : "");
        auto it = textures_.find(key);
        if (it != textures_.end()) return it->second;
        RwTexture* t = LoadTexture(id, alpha, name.substr(0, 31).c_str());
        textures_[key] = t;
        return t;
    }

    // One texture from a .dds (DXT1/DXT5 with mips) as an RW texture:
    // X8R8G8B8, or A8R8G8B8 for alpha-tested parts.
    RwTexture* LoadTexture(const std::string& id, bool alpha, const char* name) {
        std::vector<uint8_t> dds;
        if (!ReadFile(dir_ + L"\\textures\\" + std::wstring(id.begin(), id.end()) + L".dds", dds) || dds.size() < 128 ||
            memcmp(dds.data(), "DDS ", 4) != 0) {
            return nullptr;
        }
        uint32_t height = Le32(&dds[12]), width = Le32(&dds[16]), mips = std::max(1u, Le32(&dds[28]));
        bool dxt5 = memcmp(&dds[84], "DXT5", 4) == 0;
        uint32_t bpb = dxt5 ? 16 : 8;
        RwRaster* raster = RwRasterCreate(width, height, 0,
                                          rwRASTERTYPETEXTURE | (alpha ? rwRASTERFORMAT8888 : rwRASTERFORMAT888) | rwRASTERFORMATMIPMAP);
        if (!raster) return nullptr;
        int levels = std::min<int>(RwRasterGetNumLevels(raster), static_cast<int>(mips));
        size_t at = 128;
        uint32_t w = width, h = height;
        for (int level = 0; level < levels; level++) {
            uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4;
            if (at + size_t(bw) * bh * bpb > dds.size()) break;
            RwUInt8* pixels = RwRasterLock(raster, static_cast<RwUInt8>(level), rwRASTERLOCKWRITE | rwRASTERLOCKNOFETCH);
            if (!pixels) break;
            int stride = RwRasterGetStride(raster);
            for (uint32_t by = 0; by < bh; by++) {
                for (uint32_t bx = 0; bx < bw; bx++) {
                    dxt::Rgba px[16];
                    dxt::DecodeBlock(&dds[at + (size_t(by) * bw + bx) * bpb], dxt5, px);
                    for (int p = 0; p < 16; p++) {
                        uint32_t x = bx * 4 + (p & 3), y = by * 4 + (p >> 2);
                        if (x >= w || y >= h) continue;
                        RwUInt8* out = pixels + y * stride + x * 4; // B G R A
                        out[0] = px[p].c[2];
                        out[1] = px[p].c[1];
                        out[2] = px[p].c[0];
                        out[3] = alpha ? px[p].c[3] : 255;
                    }
                }
            }
            RwRasterUnlock(raster);
            at += size_t(bw) * bh * bpb;
            w = std::max(1u, w / 2);
            h = std::max(1u, h / 2);
        }
        RwTexture* texture = RwTextureCreate(raster);
        if (!texture) {
            RwRasterDestroy(raster);
            return nullptr;
        }
        RwTextureSetName(texture, name);
        RwTextureSetFilterMode(texture, rwFILTERLINEARMIPLINEAR);
        RwTextureSetAddressing(texture, rwTEXTUREADDRESSWRAP);
        TxdDef* def = CTxdStore::ms_pTxdPool->GetAt(txd_);
        if (def && def->m_pRwDictionary) RwTexDictionaryAddTexture(def->m_pRwDictionary, texture);
        return texture; // our reference stays: the cache keeps it for good
    }

    // The model (RpAtomic) from the .skom: parts become materials.
    RpAtomic* BuildAtomic(const Kind& k, int model) {
        std::vector<uint8_t> b;
        if (!ReadFile(MeshPath(k), b) || b.size() < 36) return nullptr;
        uint32_t parts = Le32(&b[8]);
        struct Part {
            std::string texture;
            bool alpha;
            const float* vertices; // pos3 normal3 uv2
            uint32_t vertexCount, indexCount;
            const uint16_t* indices;
        };
        std::vector<Part> list;
        size_t at = 36, vertexTotal = 0, triangleTotal = 0;
        for (uint32_t i = 0; i < parts; i++) {
            if (at + 36 > b.size()) return nullptr;
            Part p;
            p.texture = std::string(reinterpret_cast<const char*>(&b[at]), strnlen(reinterpret_cast<const char*>(&b[at]), 24));
            p.alpha = Le32(&b[at + 24]) & 1;
            p.vertexCount = Le32(&b[at + 28]);
            p.indexCount = Le32(&b[at + 32]);
            at += 36;
            if (at + size_t(p.vertexCount) * 32 + size_t(p.indexCount) * 2 > b.size()) return nullptr;
            p.vertices = reinterpret_cast<const float*>(&b[at]);
            at += size_t(p.vertexCount) * 32;
            p.indices = reinterpret_cast<const uint16_t*>(&b[at]);
            at += (size_t(p.indexCount) * 2 + 3) & ~size_t(3);
            vertexTotal += p.vertexCount;
            triangleTotal += p.indexCount / 3;
            list.push_back(p);
        }
        if (!vertexTotal || vertexTotal > 65535 || !triangleTotal) return nullptr;
        RpGeometry* g = RpGeometryCreate(static_cast<RwInt32>(vertexTotal), static_cast<RwInt32>(triangleTotal),
                                         rpGEOMETRYPOSITIONS | rpGEOMETRYNORMALS | rpGEOMETRYTEXTURED |
                                             rpGEOMETRYLIGHT | rpGEOMETRYMODULATEMATERIALCOLOR);
        if (!g) return nullptr;
        RpMorphTarget* mt = &g->morphTarget[0];
        RwV3d* verts = mt->verts;
        RwV3d* normals = mt->normals;
        RwTexCoords* uvs = g->texCoords[0];
        RpTriangle* tris = g->triangles;
        size_t v0 = 0, t0 = 0;
        for (const Part& p : list) {
            RpMaterial* material = RpMaterialCreate();
            if (RwTexture* texture = Texture(p.texture, p.alpha, k.ground)) RpMaterialSetTexture(material, texture);
            for (uint32_t i = 0; i < p.vertexCount; i++) {
                const float* s = p.vertices + i * 8;
                float h[3];
                ToHost(s, h);
                verts[v0 + i] = {h[0], h[1], h[2]};
                ToHost(s + 3, h);
                normals[v0 + i] = {h[0], h[1], h[2]};
                uvs[v0 + i] = {s[6], s[7]};
            }
            for (uint32_t i = 0; i + 2 < p.indexCount; i += 3, t0++) {
                RpGeometryTriangleSetVertexIndices(g, &tris[t0], static_cast<RwUInt16>(v0 + p.indices[i]),
                                                   static_cast<RwUInt16>(v0 + p.indices[i + 1]), static_cast<RwUInt16>(v0 + p.indices[i + 2]));
                RpGeometryTriangleSetMaterial(g, &tris[t0], material);
            }
            RpMaterialDestroy(material); // the geometry holds it
            v0 += p.vertexCount;
        }
        RwSphere sphere;
        RpMorphTargetCalcBoundingSphere(mt, &sphere);
        RpMorphTargetSetBoundingSphere(mt, &sphere);
        RpGeometryUnlock(g);
        RpAtomic* atomic = RpAtomicCreate();
        RpAtomicSetFrame(atomic, RwFrameCreate());
        RpAtomicSetGeometry(atomic, g, 0);
        RpGeometryDestroy(g); // the atomic holds it
        // As CFileLoader::SetRelatedModelInfoCB sets up a loaded model's atomic.
        CVisibilityPlugins::SetAtomicRenderCallback(atomic, nullptr);
        const int pluginOffset = *reinterpret_cast<int*>(0x8D608C); // CVisibilityPlugins::ms_atomicPluginOffset
        *reinterpret_cast<int16_t*>(reinterpret_cast<uint8_t*>(atomic) + pluginOffset) = static_cast<int16_t>(model);
        return atomic;
    }

    // GTA collision from Skate's (model space, host axes): welded vertices
    // in 1/128 m, triangles wound GTA's way.
    CColModel* BuildCollision(const SkateApi& api, int kind) {
        int n = api.objects_triangles(session_, static_cast<uint32_t>(kind), nullptr, 0);
        if (n <= 0) return nullptr;
        std::vector<float> t(size_t(n) * 9);
        api.objects_triangles(session_, static_cast<uint32_t>(kind), t.data(), static_cast<uint32_t>(n));
        std::unordered_map<uint64_t, uint16_t> weld;
        std::vector<int16_t> vertices;
        std::vector<uint16_t> triangles;
        CVector lo(1e9f, 1e9f, 1e9f), hi(-1e9f, -1e9f, -1e9f);
        for (int i = 0; i < n * 3; i++) {
            int16_t q[3];
            for (int a = 0; a < 3; a++) q[a] = static_cast<int16_t>(std::lround(std::fmax(-255.f, std::fmin(255.f, t[i * 3 + a])) * 128.f));
            uint64_t key = uint64_t(uint16_t(q[0])) | uint64_t(uint16_t(q[1])) << 16 | uint64_t(uint16_t(q[2])) << 32;
            auto it = weld.find(key);
            if (it == weld.end()) {
                if (vertices.size() / 3 >= 65535) return nullptr;
                it = weld.emplace(key, static_cast<uint16_t>(vertices.size() / 3)).first;
                vertices.insert(vertices.end(), q, q + 3);
            }
            triangles.push_back(it->second);
            lo = CVector(std::fmin(lo.x, t[i * 3]), std::fmin(lo.y, t[i * 3 + 1]), std::fmin(lo.z, t[i * 3 + 2]));
            hi = CVector(std::fmax(hi.x, t[i * 3]), std::fmax(hi.y, t[i * 3 + 1]), std::fmax(hi.z, t[i * 3 + 2]));
        }
        // An even count: GTA's AllocateData starts the triangles at the
        // vertices' end rounded down to 4 bytes, so with an odd count (6
        // bytes each) the first triangle overwrote the last vertex's height.
        int vertexCount = static_cast<int>(vertices.size() / 3);
        if (vertexCount & 1) vertices.insert(vertices.end(), 3, int16_t(0)), vertexCount++;
        auto* col = new CColModel();
        col->AllocateData(0, 0, 0, vertexCount, n, false);
        CCollisionData* d = col->m_pColData;
        if (!d) {
            delete col;
            return nullptr;
        }
        memcpy(d->m_pVertices, vertices.data(), vertices.size() * sizeof(int16_t));
        const Kind& k = kinds[kind];
        unsigned char surface = k.ground == "wood" ? SURFACE_WOOD_SOLID : k.ground == "metal" ? SURFACE_THICK_METAL_PLATE : SURFACE_PAVEMENT;
        for (int i = 0; i < n; i++) {
            // Skate's front faces are (B - A) x (C - A); GTA's (C - A) x (B - A).
            CColTriangle& tri = d->m_pTriangles[i];
            tri.m_nVertA = triangles[i * 3];
            tri.m_nVertB = triangles[i * 3 + 2];
            tri.m_nVertC = triangles[i * 3 + 1];
            tri.m_nMaterial = surface;
            tri.m_nLight = 0xFF;
        }
        col->m_boundBox.m_vecMin = lo;
        col->m_boundBox.m_vecMax = hi;
        col->m_boundSphere.m_vecCenter = (lo + hi) * 0.5f;
        col->m_boundSphere.m_fRadius = (hi - lo).Magnitude() * 0.5f;
        col->m_nColSlot = 0;
        col->m_bHasCollisionVolumes = false; // not streamed: no collision store slot
        kinds[kind].tris = std::move(t);     // for stacking in the menu (SurfaceBelow)
        return col;
    }

    // A model info for `id`, outside GTA's store. CModelInfo::AddAtomicModel
    // (0x4C6620) takes the next of the store's 14000 slots without checking
    // it has one: San Andreas' own objects nearly fill it, so the dropper's
    // models (one per object seen in the menu) went past its end and wrote
    // over the memory after it, and scrolling the menu crashed the game a
    // little later. Ours are made as the store makes its own (GTA's
    // CAtomicModelInfo vtable, then Init) and only reached through
    // ms_modelInfoPtrs, like every model. Kept for good, like the models.
    CAtomicModelInfo* NewAtomicModelInfo(int id) {
        // AddAtomicModel: mov eax,[count] / ... / add esi,items. A limit
        // adjuster may have moved the store: read where this code points.
        const uint8_t* add = reinterpret_cast<const uint8_t*>(0x4C6620);
        if (add[0] != 0xA1 || add[0xB] != 0x81 || add[0xC] != 0xC6) return nullptr;
        const uint32_t count = **reinterpret_cast<uint32_t* const*>(add + 1);
        uint8_t* items = *reinterpret_cast<uint8_t* const*>(add + 0xD);
        if (count == 0) return nullptr; // its items 0... are GTA's own (made at start)
        if (!storeLogged_) {
            storeLogged_ = true;
            log_("Dropper: GTA's atomic model store holds %u (of 14000 unless a limit adjuster moved it, at %p)", count, items);
        }
        void* vtable = *reinterpret_cast<void**>(items);
        constexpr size_t kSize = sizeof(CAtomicModelInfo) > 0x20 ? sizeof(CAtomicModelInfo) : 0x20; // the store's stride
        auto* mi = reinterpret_cast<CAtomicModelInfo*>(new uint8_t[kSize]());
        *reinterpret_cast<void**>(mi) = vtable;
        using InitFn = void(__thiscall*)(void*);
        reinterpret_cast<InitFn>((*reinterpret_cast<void***>(mi))[6])(mi); // Init, as AddAtomicModel calls it
        CModelInfo::ms_modelInfoPtrs[id] = mi;
        return mi;
    }

    // Makes kind's GTA model; its index, or -2.
    int BuildModel(const SkateApi& api, int kind) {
        Kind& k = kinds[kind];
        EnsureTxd();
        int id = FreeModel();
        CColModel* col = id >= 0 ? BuildCollision(api, kind) : nullptr;
        RpAtomic* atomic = col ? BuildAtomic(k, id) : nullptr;
        if (!atomic) {
            log_("Dropper: couldn't make %s (model slot %d, collision %s)", k.label.c_str(), id, col ? "ok" : "missing");
            if (col) delete col;
            return -2;
        }
        CAtomicModelInfo* mi = NewAtomicModelInfo(id);
        if (!mi) {
            log_("Dropper: couldn't make %s (no model info)", k.label.c_str());
            delete col;
            return -2;
        }
        mi->m_nTxdIndex = static_cast<short>(txd_);
        mi->m_fDrawDistance = 300.f;
        mi->bIsBackfaceCulled = false; // see-through grates are seen from both sides
        mi->SetColModel(col, true);
        mi->SetAtomic(atomic);
        mi->m_nRefCount++; // held for good (see the top)
        CStreaming::ms_aInfoForModel[id].m_nLoadState = LOADSTATE_LOADED;
        log_("Dropper: made %s as model %d (%d triangles)", k.label.c_str(), id, RpAtomicGetGeometry(atomic)->numTriangles);
        return id;
    }
};

} // namespace dropper
