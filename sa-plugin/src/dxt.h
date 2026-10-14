// DXT1/DXT5 block decoding (PC byte order), shared by skate-objects.exe and
// the plugin (the object dropper's textures).
#pragma once

#include <cstdint>

namespace dxt {

struct Rgba {
    uint8_t c[4];
};

inline void Unpack565(uint16_t v, int out[3]) {
    int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    out[0] = (r << 3) | (r >> 2);
    out[1] = (g << 2) | (g >> 4);
    out[2] = (b << 3) | (b >> 2);
}

// A colour block's 4 colours: c0 > c1 (or DXT5) = 4 colours, else 3 + clear.
inline void ColorPalette(uint16_t c0, uint16_t c1, bool fourColor, Rgba pal[4]) {
    int a[3], b[3];
    Unpack565(c0, a);
    Unpack565(c1, b);
    for (int i = 0; i < 3; i++) {
        pal[0].c[i] = uint8_t(a[i]);
        pal[1].c[i] = uint8_t(b[i]);
        pal[2].c[i] = uint8_t(fourColor ? (2 * a[i] + b[i]) / 3 : (a[i] + b[i]) / 2);
        pal[3].c[i] = uint8_t(fourColor ? (a[i] + 2 * b[i]) / 3 : 0);
    }
    pal[0].c[3] = pal[1].c[3] = pal[2].c[3] = 255;
    pal[3].c[3] = fourColor ? 255 : 0;
}

// Decodes one DXT1 (8 bytes) or DXT5 (16) block into 16 pixels, row by row.
inline void DecodeBlock(const uint8_t* blk, bool dxt5, Rgba px[16]) {
    const uint8_t* color = dxt5 ? blk + 8 : blk;
    uint16_t c0 = uint16_t(color[0] | color[1] << 8), c1 = uint16_t(color[2] | color[3] << 8);
    uint32_t bits = uint32_t(color[4]) | uint32_t(color[5]) << 8 | uint32_t(color[6]) << 16 | uint32_t(color[7]) << 24;
    Rgba pal[4];
    ColorPalette(c0, c1, dxt5 || c0 > c1, pal);
    for (int p = 0; p < 16; p++) px[p] = pal[(bits >> (2 * p)) & 3];
    if (!dxt5) return;
    int a0 = blk[0], a1 = blk[1], ap[8] = {a0, a1};
    for (int i = 0; i < 6; i++) ap[i + 2] = a0 > a1 ? ((6 - i) * a0 + (1 + i) * a1) / 7 : (i < 4 ? ((4 - i) * a0 + (1 + i) * a1) / 5 : i == 4 ? 0 : 255);
    uint64_t abits = 0;
    for (int i = 0; i < 6; i++) abits |= uint64_t(blk[2 + i]) << (8 * i);
    for (int p = 0; p < 16; p++) px[p].c[3] = uint8_t(ap[(abits >> (3 * p)) & 7]);
}

} // namespace dxt
