// skate-objects: makes the object dropper's ramps, rails and ledges from the
// player's own Skate 3 (Xbox 360) game files.
//
//   skate-objects.exe --skate <folder with data\content\parkassets.big> --out <folder>
//
// Skate 3's dropper objects live in parkassets.big: a catalog ("dynamic_db"
// XML) and one RenderWare 4 arena (.rx2) per object holding its model (half
// float vertices, 16-bit triangle lists) and its collision (a RenderWare
// ClusteredMesh with Skate's own edge data), plus one arena per texture
// (tiled Xbox 360 DXT1/DXT5). Only the skateable objects in kObjects are made.
// Output (Skate's space: Y up, metres):
//   objects.txt          group, internal name, menu label and flags per object
//   collision.rwcm       "RWCMSET1": every object's ClusteredMesh, unchanged
//                        (read by skate-data's retail_collision.rs)
//   rails.txt            Skate's own grind splines as polylines (see GrindRails)
//   meshes\<name>.skom   the model (see WriteMesh)
//   textures\<id>.dds    the diffuse textures, DXT1/DXT5 with full mip chains
// Nothing from the game is bundled with the mod.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "../src/dxt.h"

namespace {

struct ObjectInfo {
    const char* group;
    const char* name; // the catalog's model name
    const char* label;
    const char* flags = "-"; // objects.txt's 4th column, see below
};

// Flags (comma-separated): the material first, for the board's sounds
// ("wood", "metal" or "conc"); "splines" = grind on Skate's own splines (the
// rail finder finds nothing on these: offline drop tests 2026-10-07); "lie" =
// modelled standing, placed lying down.

// Skateable objects only (no bins, dumpsters, props): menu order.
const ObjectInfo kObjects[] = {
    {"Ramps", "bl_DMO_Glbl_largeQuarterPipeDeck", "Large quarter pipe + deck", "wood"},
    {"Ramps", "bm_DMO_Glbl_largeQuarterPipe", "Large quarter pipe", "wood"},
    {"Ramps", "bn_DMO_Glbl_mediumQuarterPipeDeck", "Medium quarter pipe + deck", "wood"},
    {"Ramps", "bo_DMO_Glbl_mediumQuarterPipe", "Medium quarter pipe", "wood"},
    {"Ramps", "bp_DMO_glbl_KickerRampLarge", "Large kicker", "wood"},
    {"Ramps", "bq_DMO_glbl_KickerRampMedium", "Medium kicker", "wood"},
    {"Ramps", "br_DMO_glbl_WedgeRamplarge", "Large wedge", "wood"},
    {"Ramps", "bs_DMO_glbl_WedgeRampMedium", "Medium wedge", "wood"},
    {"Ramps", "ck_dmo_Ind_ramp", "Industrial ramp", "metal"},
    {"Ramps", "cm_DMO_glbl_LoadingRamp", "Loading ramp", "metal"},
    {"Ramps", "cf_DMO_UN_CrackedGroundJump", "Cracked ground jump", "conc"},
    {"Ramps", "an_DMO_UN_PicnicTableRamp", "Picnic table ramp", "wood"},
    {"Ramps", "eh_DMO_Glbl_plywood", "Plywood", "wood"},
    {"Rails", "ba_DMO_Glbl_RailFancyMedFlatMed", "Fancy flat rail", "metal"},
    {"Rails", "bb_DMO_Glbl_RailLongBendLow", "Long bent rail (low)", "metal"},
    {"Rails", "bc_DMO_Glbl_RailLongCornerBendLow", "Corner rail (low)", "metal"},
    {"Rails", "bd_DMO_Glbl_RailLongCornerBendMed", "Corner rail (medium)", "metal"},
    {"Rails", "be_DMO_Glbl_RailLongFlatHigh", "Flat rail (high)", "metal"},
    {"Rails", "bf_DMO_Glbl_RailLongFlatLow", "Flat rail (low)", "metal"},
    {"Rails", "bg_DMO_Glbl_RailLongFlatMed", "Flat rail (medium)", "metal"},
    {"Rails", "bh_DMO_Glbl_RailLong_HiLow", "Hi-low rail", "metal"},
    {"Rails", "bi_DMO_GLBL_RailLongHiLoKink", "Hi-low kinked rail", "metal"},
    {"Rails", "bj_DMO_glbl_RailDragon", "Dragon rail", "metal"},
    {"Rails", "bk_DMO_glbl_RailRainbowUp", "Rainbow rail", "metal"},
    {"Rails", "ck_DMO_UN_GuardRailGrind", "Guard rail", "metal,splines"},
    {"Rails", "cp_dmo_Ind_flatBar", "Flat bar", "metal"},
    {"Rails", "ci_dmo_Ind_kinkedTbar", "Kinked T-bar", "metal"},
    {"Rails", "ch_dmo_Ind_Ibeam", "I-beam", "metal"},
    {"Rails", "cj_DMO_Glbl_longPipe", "Long pipe", "metal,lie"},
    {"Rails", "ei_DMO_Glbl_shortPipe", "Short pipe", "metal,lie"},
    {"Ledges", "bt_DMO_glbl_ManualPad", "Manual pad", "wood"},
    {"Ledges", "bu_DMO_Glbl_manualPadrail1", "Manual pad + rail", "wood"},
    {"Ledges", "cn_DMO_Glbl_SlideWithPlatformStair", "Slide with platform + stairs", "metal"},
    {"Ledges", "co_DMO_Glbl_StaircaseMoveable", "Staircase", "metal"},
    {"Ledges", "aa_DMO_DT_BenchFlat", "Flat bench", "conc"},
    {"Ledges", "aq_DMO_glbl_PJBench", "Park bench", "conc"},
    {"Ledges", "ar_DMO_glbl_PJBenchKinked", "Kinked park bench", "conc"},
    {"Ledges", "ap_DMO_Glbl_BenchBarcelona", "Barcelona bench", "conc"},
    {"Ledges", "ao_DMO_UN_CommuntiySkateParkBench", "Skatepark bench", "metal"},
    {"Obstacles", "cl_DMO_UN_HurdleShort", "Short hurdle", "metal"},
    {"Obstacles", "cm_DMO_UN_HurdleTall", "Tall hurdle", "metal"},
    {"Obstacles", "ak_dmo_Ind_canadianBarrier", "Jersey barrier", "conc,splines"},
    {"Obstacles", "ah_DMO_Glbl_BarrierTraffic", "Traffic barrier", "conc"},
};

std::wstring g_skate, g_out;

void Say(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vprintf(fmt, a);
    va_end(a);
    putchar('\n');
    fflush(stdout);
}

std::string Narrow(const std::wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring out(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, out.data(), n);
    return out;
}

bool WriteFile(const std::wstring& path, const void* data, size_t size) {
    std::ofstream f(path, std::ios::binary);
    f.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(f);
}

bool Exists(const std::wstring& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

uint32_t Be32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
uint16_t Be16(const uint8_t* p) {
    return uint16_t(p[0] << 8 | p[1]);
}

// Little-endian output buffer.
struct Out {
    std::vector<uint8_t> bytes;
    void Raw(const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        bytes.insert(bytes.end(), b, b + n);
    }
    void U32(uint32_t v) { Raw(&v, 4); }
    void F32(float v) { Raw(&v, 4); }
    void U16(uint16_t v) { Raw(&v, 2); }
    void Pad4() { while (bytes.size() % 4) bytes.push_back(0); }
};

// --------------------------------------------------------------- archives

// EA RefPack (QFS) decompression, appended to out (like skate_audio.cpp's).
bool RefPack(const uint8_t* src, size_t n, std::vector<uint8_t>& out) {
    if (n < 5 || src[1] != 0xFB) return false;
    size_t p = 2;
    int width = (src[0] & 0x80) ? 4 : 3;
    size_t size = 0;
    for (int i = 0; i < width; i++) size = size << 8 | src[p++];
    if (src[0] & 0x01) p += width;
    size_t base = out.size();
    out.reserve(base + size);
    auto literal = [&](size_t count) {
        if (p + count > n) return false;
        out.insert(out.end(), src + p, src + p + count);
        p += count;
        return true;
    };
    while (p < n) {
        uint8_t b0 = src[p];
        size_t lit, len, dist;
        if (b0 < 0x80) {
            if (p + 2 > n) return false;
            uint8_t b1 = src[p + 1];
            p += 2;
            lit = b0 & 3;
            len = ((b0 & 0x1C) >> 2) + 3;
            dist = ((b0 & 0x60) << 3) + b1 + 1;
        } else if (b0 < 0xC0) {
            if (p + 3 > n) return false;
            uint8_t b1 = src[p + 1], b2 = src[p + 2];
            p += 3;
            lit = (b1 >> 6) & 3;
            len = (b0 & 0x3F) + 4;
            dist = ((b1 & 0x3F) << 8) + b2 + 1;
        } else if (b0 < 0xE0) {
            if (p + 4 > n) return false;
            uint8_t b1 = src[p + 1], b2 = src[p + 2], b3 = src[p + 3];
            p += 4;
            lit = b0 & 3;
            len = ((b0 & 0x0C) << 6) + b3 + 5;
            dist = ((b0 & 0x10) << 12) + (b1 << 8) + b2 + 1;
        } else if (b0 < 0xFC) {
            p++;
            if (!literal(((b0 & 0x1F) << 2) + 4)) return false;
            continue;
        } else {
            p++;
            literal(b0 & 3);
            break;
        }
        if (!literal(lit) || dist > out.size() - base) return false;
        size_t start = out.size() - dist;
        for (size_t i = 0; i < len; i++) out.push_back(out[start + i]);
    }
    return out.size() - base == size;
}

// "chunkref": u32 version at 8, total size at 12, chunk count at 0x14; chunks
// from 0x28, each u32 size, u32 type (2 = RefPack, else stored), data. Each
// chunk's data starts 16-byte aligned.
bool Unchunk(const std::vector<uint8_t>& raw, std::vector<uint8_t>& out) {
    if (raw.size() < 0x28 || memcmp(raw.data(), "chunkref", 8) != 0) {
        out = raw;
        return true;
    }
    uint32_t total = Be32(&raw[12]), count = Be32(&raw[0x14]);
    out.clear();
    out.reserve(total);
    size_t p = 0x28;
    for (uint32_t c = 0; c < count; c++) {
        if (p + 8 > raw.size()) return false;
        uint32_t size = Be32(&raw[p]), type = Be32(&raw[p + 4]);
        size_t d = p + 8;
        if (d + size > raw.size()) return false;
        if (type == 2) {
            if (!RefPack(&raw[d], size, out)) return false;
        } else {
            out.insert(out.end(), raw.begin() + d, raw.begin() + d + size);
        }
        p = ((d + size + 8 + 15) & ~size_t(15)) - 8;
    }
    return out.size() == total;
}

// An EA "EB" v3 archive (Skate 3's .big).
struct Archive {
    std::wstring path;
    struct Entry {
        uint64_t offset;
        uint32_t stored, size; // stored: compressed size, 0 = stored plain
    };
    std::map<std::string, Entry> entries; // lower-case names

    bool Open(const std::wstring& p) {
        path = p;
        std::ifstream f(p, std::ios::binary);
        uint8_t h[0x30];
        if (!f.read(reinterpret_cast<char*>(h), sizeof h)) return false;
        if (h[0] != 'E' || h[1] != 'B' || Be16(h + 2) != 3) return false;
        uint32_t count = Be32(h + 4), namesAt = Be32(h + 12), namesSize = Be32(h + 16);
        int align = h[10], nameLen = h[20];
        std::vector<uint8_t> table(size_t(count) * 16), names(namesSize);
        f.seekg(0x30);
        f.read(reinterpret_cast<char*>(table.data()), table.size());
        f.seekg(namesAt);
        f.read(reinterpret_cast<char*>(names.data()), names.size());
        if (!f || nameLen < 3) return false;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* e = &table[size_t(i) * 16];
            size_t at = size_t(i) * nameLen + 2;
            if (at + nameLen - 2 > names.size()) return false;
            std::string name(reinterpret_cast<const char*>(&names[at]), strnlen(reinterpret_cast<const char*>(&names[at]), nameLen - 2));
            for (char& c : name) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            entries[name] = {uint64_t(Be32(e)) << align, Be32(e + 4), Be32(e + 8)};
        }
        return true;
    }

    bool Read(std::string name, std::vector<uint8_t>& out) const {
        for (char& c : name) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        auto it = entries.find(name);
        if (it == entries.end()) return false;
        const Entry& e = it->second;
        std::ifstream f(path, std::ios::binary);
        std::vector<uint8_t> raw(e.stored ? e.stored : e.size);
        f.seekg(static_cast<std::streamoff>(e.offset));
        if (!f.read(reinterpret_cast<char*>(raw.data()), raw.size())) return false;
        if (e.stored && !(raw.size() >= 8 && memcmp(raw.data(), "chunkref", 8) == 0)) {
            out.clear();
            return RefPack(raw.data(), raw.size(), out) && out.size() == e.size;
        }
        return Unchunk(raw, out) && out.size() == e.size;
    }
};

// --------------------------------------------------------------- catalog

struct Material {
    std::string type;    // dynamicObject, dynamicObjectAlphaTest...
    std::string diffuse; // texture id
};

struct CatalogEntry {
    std::string arena;               // the model's .rx2 id
    std::vector<std::string> matvars; // material ids, in model part order
};

// Attribute value after `key="` starting at `from`, within [from, end).
std::string Attr(const std::string& s, size_t from, size_t end, const char* key) {
    std::string k = std::string(key) + "=\"";
    size_t a = s.find(k, from);
    if (a == std::string::npos || a >= end) return {};
    a += k.size();
    size_t b = s.find('"', a);
    return b == std::string::npos ? std::string() : s.substr(a, b - a);
}

bool ReadCatalog(const std::string& xml, std::map<std::string, Material>& mats, std::map<std::string, CatalogEntry>& mods) {
    for (size_t at = xml.find("<mat "); at != std::string::npos; at = xml.find("<mat ", at + 1)) {
        size_t end = xml.find("</mat>", at);
        if (end == std::string::npos) return false;
        Material m;
        m.type = Attr(xml, at, end, "type");
        for (size_t sp = xml.find("<sp ", at); sp != std::string::npos && sp < end; sp = xml.find("<sp ", sp + 1)) {
            size_t close = xml.find("/>", sp);
            if (Attr(xml, sp, close, "chn") == "diffuse") m.diffuse = Attr(xml, sp, close, "id");
        }
        mats[Attr(xml, at, end, "id")] = m;
    }
    for (size_t at = xml.find("<mod "); at != std::string::npos; at = xml.find("<mod ", at + 1)) {
        size_t end = xml.find("</mod>", at);
        if (end == std::string::npos) return false;
        CatalogEntry e;
        e.arena = Attr(xml, at, end, "arenaid");
        for (size_t mv = xml.find("<matvar ", at); mv != std::string::npos && mv < end; mv = xml.find("<matvar ", mv + 1))
            e.matvars.push_back(Attr(xml, mv, xml.find("/>", mv), "id"));
        mods[Attr(xml, at, end, "n")] = e;
    }
    return !mats.empty() && !mods.empty();
}

// --------------------------------------------------------------- RW4 arenas

// Header (big-endian): entry count at 0x20, dictionary at 0x30, data base at
// 0x44. Dictionary entries are 24 bytes: pointer, size at +8, type at +20.
// A resource (type 0x00010031, pointer relative to the data base) comes just
// before the object that uses it.
struct Arena {
    const std::vector<uint8_t>* b = nullptr;
    uint32_t base = 0;
    struct Entry {
        uint32_t ptr, size, type;
    };
    std::vector<Entry> entries;

    bool Open(const std::vector<uint8_t>& bytes) {
        b = &bytes;
        if (bytes.size() < 0x5C || memcmp(bytes.data(), "\x89RW4xb2", 7) != 0) return false;
        uint32_t count = Be32(&bytes[0x20]), dict = Be32(&bytes[0x30]);
        base = Be32(&bytes[0x44]);
        if (count > 4096 || dict + uint64_t(count) * 24 > bytes.size()) return false;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* e = &bytes[dict + i * 24];
            entries.push_back({Be32(e), Be32(e + 8), Be32(e + 20)});
        }
        return true;
    }
    // Resource data used by entry i: [start, start + size).
    bool Resource(size_t i, uint32_t& start, uint32_t& size) const {
        if (i == 0 || entries[i - 1].type != 0x00010031) return false;
        start = base + entries[i - 1].ptr;
        size = entries[i - 1].size;
        return uint64_t(start) + size <= b->size();
    }
    bool Fits(uint32_t at, uint32_t n) const { return uint64_t(at) + n <= b->size(); }
};

constexpr uint32_t kTypeTexture = 0x000200E8, kTypeVertices = 0x000200EA, kTypeIndices = 0x000200EB,
                   kTypeVertexDecl = 0x000200E9, kTypeClusteredMesh = 0x00080006, kTypeSplines = 0x00EB001F;

struct Point {
    float p[3];
};
using Rail = std::vector<Point>;

// Skate's authored grind splines (0x00EB001F): u32 record count at +0,
// control point total at +4, records from +0x10's offset (0x50 bytes each:
// control points' offset at +0x30, count byte at +0x44); control points are
// vec4s (w = 1), 4 per cubic Bezier segment, segments joined end to start.
// Offsets are from the section's start. Returns polylines: straight segments
// as their two ends, curved ones sampled 8 times.
bool ReadSplines(const Arena& a, std::vector<Rail>& rails, std::string& error) {
    const std::vector<uint8_t>& b = *a.b;
    for (const Arena::Entry& e : a.entries) {
        if (e.type != kTypeSplines) continue;
        if (!a.Fits(e.ptr, e.size) || e.size < 0x20) return error = "bad grind splines", false;
        const uint8_t* s = &b[e.ptr];
        uint32_t count = Be32(s), total = Be32(s + 4), records = Be32(s + 0x10), used = 0;
        for (uint32_t r = 0; r < count; r++) {
            uint32_t at = records + r * 0x50;
            if (at + 0x50 > e.size) return error = "bad grind splines", false;
            uint32_t points = Be32(s + at + 0x30), n = s[at + 0x44];
            if (n == 0 || n % 4 || points + n * 16 > e.size) return error = "bad grind spline", false;
            auto cp = [&](uint32_t i) {
                Point q;
                for (int k = 0; k < 3; k++) {
                    uint32_t u = Be32(s + points + i * 16 + k * 4);
                    memcpy(&q.p[k], &u, 4);
                }
                return q;
            };
            auto same = [](const Point& x, const Point& y) {
                return std::abs(x.p[0] - y.p[0]) + std::abs(x.p[1] - y.p[1]) + std::abs(x.p[2] - y.p[2]) < 1e-4f;
            };
            Rail rail{cp(0)};
            for (uint32_t seg = 0; seg < n / 4; seg++) {
                Point c[4] = {cp(seg * 4), cp(seg * 4 + 1), cp(seg * 4 + 2), cp(seg * 4 + 3)};
                bool straight = same(c[0], c[1]) && same(c[2], c[3]);
                int steps = straight ? 1 : 8;
                for (int k = 1; k <= steps; k++) {
                    float t = float(k) / steps, u = 1 - t;
                    float w[4] = {u * u * u, 3 * u * u * t, 3 * u * t * t, t * t * t};
                    Point q{};
                    for (int i = 0; i < 4; i++)
                        for (int d = 0; d < 3; d++) q.p[d] += w[i] * c[i].p[d];
                    rail.push_back(q);
                }
            }
            for (const Point& q : rail)
                for (float f : q.p)
                    if (!std::isfinite(f)) return error = "non-finite grind spline", false;
            rails.push_back(std::move(rail));
            used += n;
        }
        if (used != total) return error = "grind spline count mismatch", false;
    }
    return true;
}

// Keeps the rails worth grinding: not the edges an object stands on (every
// point within 3 cm of its base) and not stubs under 25 cm.
std::vector<Rail> GrindRails(const std::vector<Rail>& rails, float base) {
    std::vector<Rail> keep;
    for (const Rail& r : rails) {
        float top = -1e9f, length = 0;
        for (size_t i = 0; i < r.size(); i++) {
            top = std::max(top, r[i].p[1]);
            if (i) {
                float d[3] = {r[i].p[0] - r[i - 1].p[0], r[i].p[1] - r[i - 1].p[1], r[i].p[2] - r[i - 1].p[2]};
                length += std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            }
        }
        if (top > base + 0.03f && length >= 0.25f) keep.push_back(r);
    }
    return keep;
}

float Half(uint16_t h) {
    uint32_t sign = uint32_t(h & 0x8000) << 16, exp = (h >> 10) & 31, man = h & 0x3FF, bits;
    if (exp == 0) {
        if (man == 0) {
            bits = sign;
        } else { // subnormal
            exp = 127 - 15 + 1;
            while (!(man & 0x400)) {
                man <<= 1;
                exp--;
            }
            bits = sign | exp << 23 | (man & 0x3FF) << 13;
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000 | man << 13;
    } else {
        bits = sign | (exp + 127 - 15) << 23 | man << 13;
    }
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

// D3DDECLTYPE_HEND3N: x and y 11 bits, z 10 bits, signed and normalized.
void Hend3n(uint32_t v, float out[3]) {
    auto s = [](uint32_t x, int bits) {
        int32_t i = int32_t(x & ((1u << bits) - 1));
        if (i >> (bits - 1)) i -= 1 << bits;
        return std::max(float(i) / float((1 << (bits - 1)) - 1), -1.f);
    };
    out[0] = s(v, 11);
    out[1] = s(v >> 11, 11);
    out[2] = s(v >> 22, 10);
}

struct Vertex {
    float pos[3], normal[3], uv[2];
};
struct Part {
    std::vector<Vertex> vertices;
    std::vector<uint16_t> indices;
    std::string texture;
    bool alphaTest = false;
};

// The one vertex layout every dropper object uses (checked when reading):
// FLOAT16_4 position, FLOAT16_2 texcoord, HEND3N binormal, HEND3N tangent.
constexpr uint32_t kStride = 20;
const uint32_t kDecl[4][3] = {{0, 0x001A2360, 0}, {8, 0x002C235F, 5}, {12, 0x002A2190, 7}, {16, 0x002A2190, 6}};

bool ReadModel(const Arena& a, std::vector<Part>& parts, std::vector<uint8_t>& collision, std::string& error) {
    const std::vector<uint8_t>& b = *a.b;
    std::vector<std::pair<uint32_t, uint32_t>> vbs, ibs; // (start, bytes / count)
    for (size_t i = 0; i < a.entries.size(); i++) {
        const Arena::Entry& e = a.entries[i];
        uint32_t start, size;
        if (e.type == kTypeVertexDecl) {
            if (!a.Fits(e.ptr, 0x10 + 4 * 16)) return error = "vertex layout out of range", false;
            if (Be16(&b[e.ptr + 8]) != 4) return error = "unexpected vertex layout", false;
            for (int k = 0; k < 4; k++) {
                const uint8_t* el = &b[e.ptr + 0x10 + k * 16];
                if (Be32(el) != kDecl[k][0] || Be32(el + 4) != kDecl[k][1] || (Be32(el + 8) >> 16) != kDecl[k][2])
                    return error = "unexpected vertex layout", false;
            }
        } else if (e.type == kTypeVertices) {
            if (!a.Resource(i, start, size)) return error = "vertex data out of range", false;
            vbs.push_back({start, size});
        } else if (e.type == kTypeIndices) {
            // D3DIndexBuffer: index count at +0x20 (the resource is padded).
            if (!a.Resource(i, start, size) || !a.Fits(e.ptr, 0x24)) return error = "index data out of range", false;
            uint32_t count = Be32(&b[e.ptr + 0x20]);
            if (count * 2 > size || count % 3) return error = "bad index count", false;
            ibs.push_back({start, count});
        } else if (e.type == kTypeClusteredMesh) {
            // The ClusteredMesh's own size field (at +80) must match its entry.
            if (!a.Fits(e.ptr, e.size) || e.size < 96 || Be32(&b[e.ptr + 80]) != e.size || Be32(&b[e.ptr + 40]) == 0)
                return error = "bad collision mesh", false;
            collision.assign(b.begin() + e.ptr, b.begin() + e.ptr + e.size);
        }
    }
    if (vbs.empty() || vbs.size() != ibs.size()) return error = "model has no matching vertex and index data", false;
    if (collision.empty()) return error = "model has no collision", false;
    for (size_t m = 0; m < vbs.size(); m++) {
        Part part;
        uint32_t vcount = vbs[m].second / kStride;
        for (uint32_t k = 0; k < vcount; k++) {
            const uint8_t* v = &b[vbs[m].first + k * kStride];
            Vertex out{};
            for (int c = 0; c < 3; c++) out.pos[c] = Half(Be16(v + c * 2));
            out.uv[0] = Half(Be16(v + 8));
            out.uv[1] = Half(Be16(v + 10));
            float bi[3], ta[3];
            Hend3n(Be32(v + 12), bi);
            Hend3n(Be32(v + 16), ta);
            // Skate's shading normal: tangent x binormal (agrees with the faces).
            float n[3] = {ta[1] * bi[2] - ta[2] * bi[1], ta[2] * bi[0] - ta[0] * bi[2], ta[0] * bi[1] - ta[1] * bi[0]};
            float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
            for (int c = 0; c < 3; c++) out.normal[c] = len > 1e-6f ? n[c] / len : (c == 1 ? 1.f : 0.f);
            for (float f : out.pos)
                if (!std::isfinite(f)) return error = "non-finite vertex", false;
            part.vertices.push_back(out);
        }
        for (uint32_t k = 0; k < ibs[m].second; k++) {
            uint16_t i = Be16(&b[ibs[m].first + k * 2]);
            if (i >= vcount) return error = "index past the vertices", false;
            part.indices.push_back(i);
        }
        parts.push_back(std::move(part));
    }
    return true;
}

// --------------------------------------------------------------- textures

// Byte offset (in blocks) of block (x, y) in an Xbox 360 tiled surface that
// is `width` blocks wide with `bpb` bytes per block (XGAddress2DTiledOffset).
uint32_t TiledOffset(uint32_t x, uint32_t y, uint32_t width, uint32_t bpb) {
    uint32_t aligned = (width + 31) & ~31u;
    uint32_t logBpp = (bpb >> 2) + ((bpb >> 1) >> (bpb >> 2));
    uint32_t macro = ((x >> 5) + (y >> 5) * (aligned >> 5)) << (logBpp + 7);
    uint32_t micro = ((x & 7) + ((y & 6) << 2)) << logBpp;
    uint32_t off = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 8) << (3 + logBpp)) + ((y & 1) << 4);
    return (((off & ~511u) << 3) + ((off & 448) << 2) + (off & 63) + ((y & 16) << 7) +
            ((((y & 8) >> 2) + (x >> 3)) & 3) * 64) >> logBpp;
}

using dxt::Rgba;
using dxt::ColorPalette;
using dxt::DecodeBlock;

uint16_t Pack565(const int c[3]) {
    auto q = [](int v, int bits) { return std::clamp((v * ((1 << bits) - 1) + 127) / 255, 0, (1 << bits) - 1); };
    return uint16_t(q(c[0], 5) << 11 | q(c[1], 6) << 5 | q(c[2], 5));
}

int Distance(const Rgba& a, const Rgba& b) {
    int d = 0;
    for (int i = 0; i < 3; i++) d += (a.c[i] - b.c[i]) * (a.c[i] - b.c[i]);
    return d;
}

// Encodes 16 pixels (lower mip levels only; level 0 keeps Skate's own blocks).
void EncodeBlock(const Rgba px[16], bool dxt5, uint8_t* out) {
    bool transparent = false;
    int lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0}, amin = 255, amax = 0;
    for (int p = 0; p < 16; p++) {
        amin = std::min<int>(amin, px[p].c[3]);
        amax = std::max<int>(amax, px[p].c[3]);
        if (!dxt5 && px[p].c[3] < 128) {
            transparent = true;
            continue;
        }
        for (int i = 0; i < 3; i++) {
            lo[i] = std::min<int>(lo[i], px[p].c[i]);
            hi[i] = std::max<int>(hi[i], px[p].c[i]);
        }
    }
    if (lo[0] > hi[0]) { // every pixel transparent
        std::fill(lo, lo + 3, 0);
        std::fill(hi, hi + 3, 0);
    }
    for (int i = 0; i < 3; i++) { // inset the box a little, like most DXT encoders
        int inset = (hi[i] - lo[i]) / 16;
        lo[i] += inset;
        hi[i] -= inset;
    }
    uint16_t c0 = Pack565(hi), c1 = Pack565(lo);
    bool fourColor = dxt5 || !transparent;
    // DXT1 picks its mode from the order: c0 > c1 = 4 colours, else 3 + clear.
    // (Equal endpoints read as 3 colours: every pixel then uses index 0.)
    if (fourColor ? c0 < c1 : c0 > c1) std::swap(c0, c1);
    Rgba pal[4];
    ColorPalette(c0, c1, dxt5 || c0 > c1, pal);
    uint32_t bits = 0;
    for (int p = 0; p < 16; p++) {
        int best = 0, bestD = INT32_MAX;
        if (!dxt5 && transparent && px[p].c[3] < 128) {
            best = 3;
        } else {
            for (int k = 0; k < (dxt5 || c0 > c1 ? 4 : 3); k++) {
                int d = Distance(px[p], pal[k]);
                if (d < bestD) bestD = d, best = k;
            }
        }
        bits |= uint32_t(best) << (2 * p);
    }
    uint8_t* color = dxt5 ? out + 8 : out;
    color[0] = uint8_t(c0), color[1] = uint8_t(c0 >> 8), color[2] = uint8_t(c1), color[3] = uint8_t(c1 >> 8);
    for (int i = 0; i < 4; i++) color[4 + i] = uint8_t(bits >> (8 * i));
    if (!dxt5) return;
    int a0 = amax, a1 = amin, ap[8] = {a0, a1};
    uint64_t abits = 0;
    if (a0 > a1) {
        for (int i = 0; i < 6; i++) ap[i + 2] = ((6 - i) * a0 + (1 + i) * a1) / 7;
        for (int p = 0; p < 16; p++) {
            int best = 0, bestD = INT32_MAX;
            for (int k = 0; k < 8; k++) {
                int d = std::abs(px[p].c[3] - ap[k]);
                if (d < bestD) bestD = d, best = k;
            }
            abits |= uint64_t(best) << (3 * p);
        }
    }
    out[0] = uint8_t(a0), out[1] = uint8_t(a1);
    for (int i = 0; i < 6; i++) out[2 + i] = uint8_t(abits >> (8 * i));
}

struct Texture {
    uint32_t width = 0, height = 0;
    bool dxt5 = false;
    std::vector<std::vector<uint8_t>> mips; // PC-order DXT blocks per level
};

// A texture arena: the GPU texture fetch constant sits at +0x1C of the
// texture object (dword 0: tiled flag in bit 31; dword 1: format in bits 0-5,
// endian swap in bits 6-7; dword 2: width-1 and height-1, 13 bits each).
bool ReadTexture(const Arena& a, Texture& t, std::string& error) {
    const std::vector<uint8_t>& b = *a.b;
    for (size_t i = 0; i < a.entries.size(); i++) {
        const Arena::Entry& e = a.entries[i];
        if (e.type != kTypeTexture) continue;
        uint32_t start, size;
        if (!a.Resource(i, start, size) || !a.Fits(e.ptr, 0x28)) return error = "texture out of range", false;
        uint32_t f0 = Be32(&b[e.ptr + 0x1C]), f1 = Be32(&b[e.ptr + 0x20]), f2 = Be32(&b[e.ptr + 0x24]);
        bool tiled = f0 >> 31;
        uint32_t format = f1 & 0x3F, endian = (f1 >> 6) & 3;
        if (format != 0x12 && format != 0x14) return error = "unsupported texture format " + std::to_string(format), false;
        if (endian != 1) return error = "unexpected texture byte order", false;
        t.dxt5 = format == 0x14;
        t.width = (f2 & 0x1FFF) + 1;
        t.height = ((f2 >> 13) & 0x1FFF) + 1;
        uint32_t bpb = t.dxt5 ? 16 : 8, bw = (t.width + 3) / 4, bh = (t.height + 3) / 4;
        std::vector<uint8_t> level(size_t(bw) * bh * bpb);
        for (uint32_t by = 0; by < bh; by++) {
            for (uint32_t bx = 0; bx < bw; bx++) {
                uint64_t from = uint64_t(tiled ? TiledOffset(bx, by, bw, bpb) : by * bw + bx) * bpb;
                if (from + bpb > size) return error = "texture data out of range", false;
                uint8_t* to = &level[(size_t(by) * bw + bx) * bpb];
                const uint8_t* src = &b[start + size_t(from)];
                for (uint32_t k = 0; k < bpb; k += 2) { // 8-in-16 byte swap
                    to[k] = src[k + 1];
                    to[k + 1] = src[k];
                }
            }
        }
        // Lower levels: decode, average 2x2, re-encode.
        std::vector<Rgba> img(size_t(t.width) * t.height);
        for (uint32_t by = 0; by < bh; by++)
            for (uint32_t bx = 0; bx < bw; bx++) {
                Rgba px[16];
                DecodeBlock(&level[(size_t(by) * bw + bx) * bpb], t.dxt5, px);
                for (int p = 0; p < 16; p++) {
                    uint32_t x = bx * 4 + (p & 3), y = by * 4 + (p >> 2);
                    if (x < t.width && y < t.height) img[size_t(y) * t.width + x] = px[p];
                }
            }
        t.mips.push_back(std::move(level));
        uint32_t w = t.width, h = t.height;
        while (w > 1 || h > 1) {
            uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2);
            std::vector<Rgba> next(size_t(nw) * nh);
            for (uint32_t y = 0; y < nh; y++)
                for (uint32_t x = 0; x < nw; x++)
                    for (int c = 0; c < 4; c++) {
                        int sum = 0, most = 0;
                        for (int k = 0; k < 4; k++) {
                            uint32_t sx = std::min(w - 1, x * 2 + (k & 1)), sy = std::min(h - 1, y * 2 + (k >> 1));
                            sum += img[size_t(sy) * w + sx].c[c];
                            most = std::max<int>(most, img[size_t(sy) * w + sx].c[c]);
                        }
                        // Alpha-tested grates (the DXT5 textures) keep their
                        // strongest alpha: averaged, thin bars fell under
                        // GTA's alpha cut-off and vanished a few metres away.
                        next[size_t(y) * nw + x].c[c] = uint8_t(c == 3 && t.dxt5 ? most : (sum + 2) / 4);
                    }
            img.swap(next);
            w = nw, h = nh;
            uint32_t nbw = (w + 3) / 4, nbh = (h + 3) / 4;
            std::vector<uint8_t> lv(size_t(nbw) * nbh * bpb);
            for (uint32_t by = 0; by < nbh; by++)
                for (uint32_t bx = 0; bx < nbw; bx++) {
                    Rgba px[16];
                    for (int p = 0; p < 16; p++) {
                        uint32_t x = std::min(w - 1, bx * 4 + (p & 3)), y = std::min(h - 1, by * 4 + (p >> 2));
                        px[p] = img[size_t(y) * w + x];
                    }
                    EncodeBlock(px, t.dxt5, &lv[(size_t(by) * nbw + bx) * bpb]);
                }
            t.mips.push_back(std::move(lv));
        }
        return true;
    }
    return error = "no texture in the arena", false;
}

bool WriteDds(const std::wstring& path, const Texture& t) {
    Out o;
    o.Raw("DDS ", 4);
    o.U32(124);
    o.U32(0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000); // caps, height, width, pixel format, mip count, linear size
    o.U32(t.height);
    o.U32(t.width);
    o.U32(uint32_t(t.mips[0].size()));
    o.U32(0);
    o.U32(uint32_t(t.mips.size()));
    for (int i = 0; i < 11; i++) o.U32(0);
    o.U32(32);  // pixel format size
    o.U32(0x4); // DDPF_FOURCC
    o.Raw(t.dxt5 ? "DXT5" : "DXT1", 4);
    for (int i = 0; i < 5; i++) o.U32(0);
    o.U32(0x1000 | 0x400000 | 0x8); // texture, mipmap, complex
    for (int i = 0; i < 4; i++) o.U32(0);
    for (const auto& m : t.mips) o.Raw(m.data(), m.size());
    return WriteFile(path, o.bytes.data(), o.bytes.size());
}

// --------------------------------------------------------------- output

// .skom (little-endian): "SKOM", u32 version 1, u32 part count, f32 bounds
// min[3] and max[3] (model and collision); per part: char texture[24] (id,
// zero-padded), u32 flags (1 = alpha test), u32 vertex count, u32 index count,
// vertices (f32 position[3], normal[3], uv[2]), u16 indices (triangle list,
// counter-clockwise front faces), padded to 4 bytes.
bool WriteMesh(const std::wstring& path, const std::vector<Part>& parts, const float lo[3], const float hi[3]) {
    Out o;
    o.Raw("SKOM", 4);
    o.U32(1);
    o.U32(uint32_t(parts.size()));
    for (int i = 0; i < 3; i++) o.F32(lo[i]);
    for (int i = 0; i < 3; i++) o.F32(hi[i]);
    for (const Part& p : parts) {
        char tex[24] = {};
        strncpy_s(tex, p.texture.c_str(), _TRUNCATE);
        o.Raw(tex, sizeof tex);
        o.U32(p.alphaTest ? 1 : 0);
        o.U32(uint32_t(p.vertices.size()));
        o.U32(uint32_t(p.indices.size()));
        for (const Vertex& v : p.vertices) o.Raw(&v, sizeof v);
        for (uint16_t i : p.indices) o.U16(i);
        o.Pad4();
    }
    return WriteFile(path, o.bytes.data(), o.bytes.size());
}

// Bounds of a ClusteredMesh's vertices (decoded like retail_collision.rs).
void CollisionBounds(const std::vector<uint8_t>& m, float lo[3], float hi[3]) {
    uint32_t table = Be32(&m[52]), count = Be32(&m[64]);
    uint32_t g = Be32(&m[56]);
    float gran;
    memcpy(&gran, &g, 4);
    for (uint32_t c = 0; c < count && table + c * 4 + 4 <= m.size(); c++) {
        uint32_t at = Be32(&m[table + c * 4]);
        if (at + 16 > m.size()) continue;
        uint32_t n = m[at + 10], mode = m[at + 12];
        for (uint32_t i = 0; i < n; i++) {
            float p[3];
            for (int k = 0; k < 3; k++) {
                if (mode == 1 && at + 28 + i * 6 + k * 2 + 2 <= m.size())
                    p[k] = float(int32_t(Be32(&m[at + 16 + k * 4])) + int32_t(Be16(&m[at + 28 + i * 6 + k * 2]))) * gran;
                else if (mode == 0 && at + 16 + i * 16 + k * 4 + 4 <= m.size()) {
                    uint32_t u = Be32(&m[at + 16 + i * 16 + k * 4]);
                    memcpy(&p[k], &u, 4);
                } else if (mode == 2 && at + 16 + i * 12 + k * 4 + 4 <= m.size())
                    p[k] = float(int32_t(Be32(&m[at + 16 + i * 12 + k * 4]))) * gran;
                else
                    p[k] = 0;
            }
            for (int k = 0; k < 3; k++) lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]);
        }
    }
}

bool Make() {
    std::wstring big = g_skate + L"\\data\\content\\parkassets.big";
    Archive archive;
    if (!archive.Open(big)) {
        Say("ERROR: can't read %s", Narrow(big).c_str());
        return false;
    }
    std::vector<uint8_t> raw;
    if (!archive.Read("dynamic_db_x946ad45d_000.xml", raw)) {
        Say("ERROR: the object catalog is missing from parkassets.big");
        return false;
    }
    std::map<std::string, Material> mats;
    std::map<std::string, CatalogEntry> mods;
    if (!ReadCatalog(std::string(raw.begin(), raw.end()), mats, mods)) {
        Say("ERROR: can't read the object catalog");
        return false;
    }
    CreateDirectoryW(g_out.c_str(), nullptr);
    CreateDirectoryW((g_out + L"\\meshes").c_str(), nullptr);
    CreateDirectoryW((g_out + L"\\textures").c_str(), nullptr);

    Out collision;
    collision.Raw("RWCMSET1", 8);
    collision.U32(0); // count, filled in at the end
    std::string list = "# group\tname\tlabel\tflags (made by skate-objects from the player's Skate 3)\n";
    std::string rails = "# name\tgrind rail points x,y,z (Skate's own splines, without the edges objects stand on)\n";
    std::map<std::string, bool> textures;
    uint32_t made = 0, railCount = 0;
    for (const ObjectInfo& o : kObjects) {
        auto mod = mods.find(o.name);
        std::vector<uint8_t> bytes;
        Arena arena;
        std::vector<Part> parts;
        std::vector<uint8_t> mesh;
        std::vector<Rail> splines;
        std::string error;
        if (mod == mods.end()) {
            error = "not in the catalog";
        } else if (!archive.Read(mod->second.arena + ".rx2", bytes) || !arena.Open(bytes)) {
            error = "model missing";
        } else if (ReadModel(arena, parts, mesh, error) && ReadSplines(arena, splines, error) &&
                   parts.size() != mod->second.matvars.size()) {
            error = "model parts don't match its materials";
        }
        if (!error.empty()) {
            Say("  skipped %s: %s", o.name, error.c_str());
            continue;
        }
        for (size_t i = 0; i < parts.size(); i++) {
            auto m = mats.find(mod->second.matvars[i]);
            if (m == mats.end()) continue;
            parts[i].texture = m->second.diffuse;
            parts[i].alphaTest = m->second.type.find("AlphaTest") != std::string::npos;
            textures[m->second.diffuse] = true;
        }
        float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
        for (const Part& p : parts)
            for (const Vertex& v : p.vertices)
                for (int k = 0; k < 3; k++) lo[k] = std::min(lo[k], v.pos[k]), hi[k] = std::max(hi[k], v.pos[k]);
        CollisionBounds(mesh, lo, hi);
        if (!WriteMesh(g_out + L"\\meshes\\" + Wide(o.name) + L".skom", parts, lo, hi)) {
            Say("ERROR: can't write the meshes");
            return false;
        }
        uint32_t nameLength = uint32_t(strlen(o.name));
        collision.U32(nameLength);
        collision.Raw(o.name, nameLength);
        collision.U32(uint32_t(mesh.size()));
        collision.Raw(mesh.data(), mesh.size());
        list += std::string(o.group) + "\t" + o.name + "\t" + o.label + "\t" + o.flags + "\n";
        for (const Rail& r : GrindRails(splines, lo[1])) {
            rails += o.name;
            char buf[64];
            for (size_t i = 0; i < r.size(); i++) {
                snprintf(buf, sizeof buf, "%c%.4f,%.4f,%.4f", i ? ' ' : '\t', r[i].p[0], r[i].p[1], r[i].p[2]);
                rails += buf;
            }
            rails += "\n";
            railCount++;
        }
        made++;
    }
    uint32_t madeTextures = 0;
    for (const auto& [id, _] : textures) {
        std::vector<uint8_t> bytes;
        Arena arena;
        Texture t;
        std::string error;
        if (!archive.Read(id + ".rx2", bytes) || !arena.Open(bytes))
            error = "missing";
        else if (ReadTexture(arena, t, error) && !WriteDds(g_out + L"\\textures\\" + Wide(id) + L".dds", t))
            error = "can't write it";
        if (!error.empty()) {
            Say("  texture %s: %s", id.c_str(), error.c_str());
            continue;
        }
        madeTextures++;
    }
    memcpy(&collision.bytes[8], &made, 4);
    if (!made || !WriteFile(g_out + L"\\collision.rwcm", collision.bytes.data(), collision.bytes.size()) ||
        !WriteFile(g_out + L"\\objects.txt", list.data(), list.size()) ||
        !WriteFile(g_out + L"\\rails.txt", rails.data(), rails.size())) {
        Say("ERROR: no objects could be made");
        return false;
    }
    Say("Objects: %u of %zu made, %u grind rails, %u of %zu textures", made, std::size(kObjects), railCount, madeTextures,
        textures.size());
    return made == std::size(kObjects) && madeTextures == textures.size();
}

// --------------------------------------------------------------- X-ray skeleton

// Skate 3's Hall of Meat skeleton ("dem_bones", marquee.big): 19 pieces
// (skull, neck, ribcage, lower spine, hips, and each side's bicep, forearm,
// hand, thigh, calf, ankle, toes), one RW4 arena each: SHORT4N positions
// (/16384, +0.8 m up: Skate's character packing), HEND3N normals, SHORT2N
// texture coordinates, UBYTE4 blend indices and weights (24 bytes); the
// indices go through the mesh's own list (EB0023: count at +0x48, u16 list
// at its offset at +0x4C) into its palette (EB0001: inverse binds at +0x20's
// offset, name offsets at +0x28's, count in +0x34's high half). Skate's
// model space: Y up, +Z forward, the left side at +X, metres.
//
// The mod fits them to CJ, not to Skate's skater: every vertex is written
// against a SEGMENT of the body (Skate joint to Skate joint, below), as how
// far along it (a share of its length) and how far off it, forward and to
// the side; the plugin rebuilds it on the matching San Andreas bones, each
// segment stretched to CJ's own length, so the bones end at his joints.
//
//   xray\skeleton.skxr: "SKXRAY01", u32 segment count, per segment u8 SA
//   bone, u8 SA end bone (0: none, `a` in metres along SA parent -> bone),
//   u8 SA parent, u8 reference (0 the body's forward, 1 its up); u32 piece
//   count, per piece: char name[16], u32 vertex count, u32 index count,
//   vertices (u8 segment, u8 pad[3], f32 a, f, s, normal a, f, s, u, v),
//   u16 indices (padded to 4); then the texture: u32 width, height, RGBA.
struct XraySeg {
    const char* from; // Skate joint it starts at
    const char* to;   // and ends at (nullptr: none, along `parent` -> `from`)
    const char* parent;
    int sa, saTo, saParent; // San Andreas bone ids (ePedBones)
};
const XraySeg kXraySegs[] = {
    {"hips", "spine1", nullptr, 2, 3, 0},
    {"spine1", "spine3", nullptr, 3, 4, 0},
    {"spine3", "neck", nullptr, 4, 5, 0},
    {"neck", "head", nullptr, 5, 8, 0},
    {"head", nullptr, "neck", 8, 0, 5},
    {"rightshoulder", "rightarm", nullptr, 21, 22, 0},
    {"rightarm", "rightforearm", nullptr, 22, 23, 0},
    {"rightforearm", "righthand", nullptr, 23, 24, 0},
    {"righthand", "righthandmiddle1", nullptr, 24, 25, 0},
    {"leftshoulder", "leftarm", nullptr, 31, 32, 0},
    {"leftarm", "leftforearm", nullptr, 32, 33, 0},
    {"leftforearm", "lefthand", nullptr, 33, 34, 0},
    {"lefthand", "lefthandmiddle1", nullptr, 34, 35, 0},
    {"rightupleg", "rightleg", nullptr, 51, 52, 0},
    {"rightleg", "rightfoot", nullptr, 52, 53, 0},
    {"rightfoot", "righttoebase", nullptr, 53, 54, 0},
    {"righttoebase", nullptr, "rightfoot", 54, 0, 53},
    {"leftupleg", "leftleg", nullptr, 41, 42, 0},
    {"leftleg", "leftfoot", nullptr, 42, 43, 0},
    {"leftfoot", "lefttoebase", nullptr, 43, 44, 0},
    {"lefttoebase", nullptr, "leftfoot", 44, 0, 43},
};

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}

// Which segment a Skate bone's vertices go on (fingers ride on the hand).
int XraySegOf(const std::string& bone) {
    std::string b = Lower(bone);
    for (const char* side : {"right", "left"}) {
        std::string s = side;
        if (b.rfind(s + "hand", 0) == 0 || b.rfind(s + "inhand", 0) == 0) return s == "right" ? 8 : 12;
    }
    static const std::map<std::string, int> kOf = {
        {"hips", 0}, {"spine", 0}, {"spine1", 1}, {"spine2", 1}, {"spine3", 2}, {"neck", 3}, {"neck1", 3}, {"head", 4},
        {"rightshoulder", 5}, {"rightarm", 6}, {"rightforearm", 7}, {"leftshoulder", 9}, {"leftarm", 10}, {"leftforearm", 11},
        {"rightupleg", 13}, {"rightleg", 14}, {"rightfoot", 15}, {"righttoebase", 16},
        {"leftupleg", 17}, {"leftleg", 18}, {"leftfoot", 19}, {"lefttoebase", 20}};
    auto it = kOf.find(b);
    return it == kOf.end() ? -1 : it->second;
}

struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 Sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float Dot3(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Cross3(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 Scale3(V3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
V3 Unit(V3 a) {
    float l = std::sqrt(Dot3(a, a));
    return l > 1e-9f ? Scale3(a, 1.f / l) : V3{0, 1, 0};
}

struct XrayVertex {
    uint8_t seg, pad[3] = {};
    float a, f, s, na, nf, ns, u, v;
};
struct XrayPiece {
    std::string name;
    std::vector<XrayVertex> vertices;
    std::vector<uint16_t> indices;
    // as read, before the segments are known
    std::vector<V3> pos, normal;
    std::vector<int> seg;
    std::vector<float> uv;
};

int16_t S16(const uint8_t* p) {
    return int16_t(Be16(p));
}
float F32At(const uint8_t* p) {
    uint32_t u = Be32(p);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

// One piece's arena: its name, vertices (model space) with each one's
// strongest bone's segment, triangles, texture id; its palette's joints into
// `joints` (lower-case names).
bool ReadXrayPiece(const Arena& a, XrayPiece& piece, std::string& texture, std::map<std::string, V3>& joints, std::string& error) {
    const std::vector<uint8_t>& b = *a.b;
    uint32_t vbStart = 0, vbSize = 0, ibStart = 0, ibCount = 0, pal = 0, map = 0, mapSize = 0;
    for (size_t i = 0; i < a.entries.size(); i++) {
        const Arena::Entry& e = a.entries[i];
        uint32_t start, size;
        if (e.type == kTypeVertexDecl) {
            static const uint32_t kTypes[5] = {0x001A215A, 0x002A2190, 0x002C2159, 0x001A2286, 0x001A2286};
            if (!a.Fits(e.ptr, 0x10 + 5 * 16) || Be16(&b[e.ptr + 8]) != 5) return error = "unexpected vertex layout", false;
            for (int k = 0; k < 5; k++)
                if (Be32(&b[e.ptr + 0x10 + k * 16 + 4]) != kTypes[k]) return error = "unexpected vertex layout", false;
        } else if (e.type == kTypeVertices) {
            if (!a.Resource(i, vbStart, vbSize)) return error = "vertex data out of range", false;
        } else if (e.type == kTypeIndices) {
            if (!a.Resource(i, start, size) || !a.Fits(e.ptr, 0x24)) return error = "index data out of range", false;
            ibStart = start, ibCount = Be32(&b[e.ptr + 0x20]);
            if (ibCount * 2 > size || ibCount % 3) return error = "bad index count", false;
        } else if (e.type == 0x00EB0001) {
            pal = e.ptr;
        } else if (e.type == 0x00EB0023) {
            map = e.ptr, mapSize = e.size;
        } else if (e.type == 0x00EB0005 && a.Fits(e.ptr, e.size)) {
            std::string s(b.begin() + e.ptr, b.begin() + e.ptr + e.size);
            size_t at = s.find("diffuse_0_0x");
            if (at != std::string::npos) texture = s.substr(at + 10, 18);
        }
    }
    if (!vbSize || !ibCount || !pal || !map || mapSize < 0x50) return error = "incomplete model", false;
    // The palette.
    if (!a.Fits(pal, 0x40)) return error = "palette out of range", false;
    uint32_t mats = pal + Be32(&b[pal + 0x20]), offs = pal + Be32(&b[pal + 0x28]), n = Be32(&b[pal + 0x34]) >> 16;
    if (!n || n > 64 || !a.Fits(mats, n * 64) || !a.Fits(offs, n * 4)) return error = "bad palette", false;
    std::vector<std::string> names;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t at = pal + Be32(&b[offs + k * 4]);
        if (!a.Fits(at, 1)) return error = "bad palette name", false;
        names.push_back(Lower(reinterpret_cast<const char*>(&b[at])));
        // Inverse bind, columns: local = R v + t; the joint is -R^T t.
        float m[16];
        for (int c = 0; c < 16; c++) m[c] = F32At(&b[mats + k * 64 + c * 4]);
        V3 t{m[12], m[13], m[14]};
        joints[names.back()] = {-(m[0] * t.x + m[1] * t.y + m[2] * t.z), -(m[4] * t.x + m[5] * t.y + m[6] * t.z),
                                -(m[8] * t.x + m[9] * t.y + m[10] * t.z)};
    }
    // Blend index -> palette entry.
    uint32_t mapCount = Be32(&b[map + 0x48]), mapAt = map + Be32(&b[map + 0x4C]);
    if (!mapCount || !a.Fits(mapAt, mapCount * 2)) return error = "bad bone map", false;
    std::vector<int> segOf;
    for (uint32_t k = 0; k < mapCount; k++) {
        uint32_t p = Be16(&b[mapAt + k * 2]);
        segOf.push_back(p < names.size() ? XraySegOf(names[p]) : -1);
    }
    for (uint32_t v = 0; v + 24 <= vbSize; v += 24) {
        const uint8_t* p = &b[vbStart + v];
        piece.pos.push_back({S16(p) / 16384.f, S16(p + 2) / 16384.f + 0.8f, S16(p + 4) / 16384.f});
        float nm[3];
        Hend3n(Be32(p + 8), nm);
        piece.normal.push_back(Unit({nm[0], nm[1], nm[2]}));
        piece.uv.push_back(S16(p + 12) / 32767.f);
        piece.uv.push_back(S16(p + 14) / 32767.f);
        int best = 0, weight = -1;
        for (int k = 0; k < 4; k++)
            if (p[20 + k] > weight) weight = p[20 + k], best = p[16 + k];
        int seg = best < int(segOf.size()) ? segOf[best] : -1;
        if (seg < 0) return error = "a vertex on a bone with no segment", false;
        piece.seg.push_back(seg);
    }
    for (uint32_t k = 0; k < ibCount; k++) {
        uint16_t i = Be16(&b[ibStart + k * 2]);
        if (i >= piece.pos.size()) return error = "index past the vertices", false;
        piece.indices.push_back(i);
    }
    return true;
}

bool MakeXray() {
    std::wstring path = g_skate + L"\\data\\content\\marquee.big";
    Archive archive;
    if (!archive.Open(path)) {
        Say("  X-ray skeleton: can't read %s", Narrow(path).c_str());
        return false;
    }
    std::vector<XrayPiece> pieces;
    std::map<std::string, V3> joints;
    std::string texture;
    for (const auto& [name, entry] : archive.entries) {
        if (name.rfind("0x2c7f3811", 0) != 0 || entry.size > (4u << 20)) continue; // character models
        std::vector<uint8_t> bytes;
        if (!archive.Read(name, bytes)) continue;
        std::string s(bytes.begin(), bytes.end());
        size_t at = s.find("dem_bones_");
        if (at == std::string::npos) continue;
        size_t end = s.find("_0x", at);
        if (end == std::string::npos) continue;
        XrayPiece piece;
        piece.name = s.substr(at + 10, end - at - 10);
        Arena arena;
        std::string error, tex;
        if (!arena.Open(bytes) || !ReadXrayPiece(arena, piece, tex, joints, error)) {
            Say("  X-ray skeleton: %s: %s", piece.name.c_str(), error.empty() ? "not a model" : error.c_str());
            return false;
        }
        if (texture.empty()) texture = tex;
        pieces.push_back(std::move(piece));
    }
    if (pieces.size() != 19) {
        Say("  X-ray skeleton: %zu of Skate 3's 19 bones found", pieces.size());
        return false;
    }
    // The body's forward and up at rest (Skate: +Z, +Y), from its joints.
    auto joint = [&](const char* name, V3& out) {
        auto it = joints.find(name);
        if (it == joints.end()) return false;
        out = it->second;
        return true;
    };
    V3 hips, head, ra, la;
    if (!joint("hips", hips) || !joint("head", head) || !joint("rightarm", ra) || !joint("leftarm", la)) {
        Say("  X-ray skeleton: the skeleton's joints are missing");
        return false;
    }
    V3 up = Unit(Sub(head, hips)), forward = Unit(Cross3(up, Unit(Sub(ra, la))));
    // Each segment's frame at rest: start joint, along, forward, side, length.
    struct Frame {
        V3 o, a, f, s;
        float length = 0;
        int ref = 0;
    };
    std::vector<Frame> frames;
    for (const XraySeg& g : kXraySegs) {
        Frame fr;
        V3 to, parent;
        if (!joint(g.from, fr.o) || (g.to && !joint(g.to, to)) || (!g.to && !joint(g.parent, parent))) {
            Say("  X-ray skeleton: joint %s missing", g.from);
            return false;
        }
        if (g.to) fr.a = Unit(Sub(to, fr.o)), fr.length = std::sqrt(Dot3(Sub(to, fr.o), Sub(to, fr.o)));
        else fr.a = Unit(Sub(fr.o, parent));
        fr.ref = std::fabs(Dot3(fr.a, forward)) > 0.8f ? 1 : 0; // along the body's forward (the feet): its up instead
        V3 r = fr.ref ? up : forward;
        fr.f = Unit(Sub(r, Scale3(fr.a, Dot3(r, fr.a))));
        fr.s = Cross3(fr.a, fr.f);
        frames.push_back(fr);
    }
    for (XrayPiece& p : pieces) {
        for (size_t i = 0; i < p.pos.size(); i++) {
            const Frame& fr = frames[size_t(p.seg[i])];
            V3 d = Sub(p.pos[i], fr.o), n = p.normal[i];
            XrayVertex v{};
            v.seg = uint8_t(p.seg[i]);
            v.a = Dot3(d, fr.a) / (fr.length > 0 ? fr.length : 1.f);
            v.f = Dot3(d, fr.f), v.s = Dot3(d, fr.s);
            v.na = Dot3(n, fr.a), v.nf = Dot3(n, fr.f), v.ns = Dot3(n, fr.s);
            v.u = p.uv[i * 2], v.v = p.uv[i * 2 + 1];
            p.vertices.push_back(v);
        }
    }
    // The bones' texture (Skate's "character.default_hom" diffuse), as RGBA.
    std::vector<uint8_t> bytes;
    Arena arena;
    Texture t;
    std::string error;
    Archive characters; // the texture may sit with the create-a-character ones
    bool found = !texture.empty() && (archive.Read(texture + ".rx2", bytes) ||
                                      (characters.Open(g_skate + L"\\data\\content\\createacharacter.big") && characters.Read(texture + ".rx2", bytes)));
    if (!found || !arena.Open(bytes) || !ReadTexture(arena, t, error)) {
        Say("  X-ray skeleton: texture %s: %s", texture.c_str(), error.empty() ? "missing" : error.c_str());
        return false;
    }
    std::vector<uint8_t> rgba(size_t(t.width) * t.height * 4);
    uint32_t bw = (t.width + 3) / 4, bh = (t.height + 3) / 4, bpb = t.dxt5 ? 16 : 8;
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            Rgba px[16];
            DecodeBlock(&t.mips[0][(size_t(by) * bw + bx) * bpb], t.dxt5, px);
            for (int k = 0; k < 16; k++) {
                uint32_t x = bx * 4 + (k & 3), y = by * 4 + (k >> 2);
                if (x < t.width && y < t.height) memcpy(&rgba[(size_t(y) * t.width + x) * 4], px[k].c, 4);
            }
        }
    Out o;
    o.Raw("SKXRAY01", 8);
    o.U32(uint32_t(std::size(kXraySegs)));
    for (size_t i = 0; i < std::size(kXraySegs); i++) {
        const XraySeg& g = kXraySegs[i];
        uint8_t row[4] = {uint8_t(g.sa), uint8_t(g.saTo), uint8_t(g.saParent), uint8_t(frames[i].ref)};
        o.Raw(row, 4);
    }
    o.U32(uint32_t(pieces.size()));
    for (const XrayPiece& p : pieces) {
        char name[16] = {};
        strncpy_s(name, p.name.c_str(), _TRUNCATE);
        o.Raw(name, sizeof name);
        o.U32(uint32_t(p.vertices.size()));
        o.U32(uint32_t(p.indices.size()));
        for (const XrayVertex& v : p.vertices) o.Raw(&v, sizeof v);
        for (uint16_t i : p.indices) o.U16(i);
        o.Pad4();
    }
    o.U32(t.width);
    o.U32(t.height);
    o.Raw(rgba.data(), rgba.size());
    CreateDirectoryW((g_out + L"\\xray").c_str(), nullptr);
    if (!WriteFile(g_out + L"\\xray\\skeleton.skxr", o.bytes.data(), o.bytes.size())) {
        Say("  X-ray skeleton: can't write it");
        return false;
    }
    size_t verts = 0;
    for (const XrayPiece& p : pieces) verts += p.vertices.size();
    Say("X-ray skeleton: %zu bones, %zu vertices, texture %ux%u", pieces.size(), verts, t.width, t.height);
    return true;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--skate" && i + 1 < argc) g_skate = argv[++i];
        else if (a == L"--out" && i + 1 < argc) g_out = argv[++i];
    }
    if (g_skate.empty() || g_out.empty()) {
        Say("usage: skate-objects --skate <Skate 3 folder> --out <folder>");
        return 2;
    }
    while (!g_skate.empty() && (g_skate.back() == L'\\' || g_skate.back() == L'/')) g_skate.pop_back();
    if (!Exists(g_skate + L"\\data\\content\\parkassets.big")) {
        Say("ERROR: %s has no data\\content\\parkassets.big (pick the folder with Skate 3's default.xex)", Narrow(g_skate).c_str());
        return 2;
    }
    bool ok = Make();
    // Hall of Meat's X-ray bones: optional (a failure leaves the plugin's
    // drawn-line skeleton; the dropper's objects stand either way).
    if (ok && !MakeXray()) Say("  (the X-ray skeleton wasn't made: Hall of Meat draws plain bones)");
    Say(ok ? "Skate 3 objects ready" : "ERROR: some objects could not be made");
    return ok ? 0 : 1;
}
