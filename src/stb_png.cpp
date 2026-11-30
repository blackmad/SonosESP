/**
 * stb_png.cpp
 * PNG decoder for the Favorites grid. Used instead of PNGdec there because it
 * reads INTERLACED PNGs (NTS's channel logos) and returns alpha, so the backdrop
 * behind a transparent logo can be chosen for contrast.
 *
 * A second, PNG-only instance of stb_image. STB_IMAGE_STATIC gives every stb
 * symbol internal linkage, so it cannot collide with the JPEG-only instance in
 * stb_jpeg.cpp. Allocations go to PSRAM, dimensions are capped before decode.
 *
 * Entry point: decodePNGStb() — RGB565 LE in PSRAM (caller heap_caps_free()s).
 */

#include <Arduino.h>
#include <esp_heap_caps.h>

#define STBI_MALLOC(sz)       heap_caps_malloc((sz), MALLOC_CAP_SPIRAM)
#define STBI_REALLOC(p, sz)   heap_caps_realloc((p), (sz), MALLOC_CAP_SPIRAM)
#define STBI_FREE(p)          heap_caps_free(p)
#define STBI_ONLY_PNG
#define STBI_MAX_DIMENSIONS   1024
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STB_IMAGE_STATIC
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#pragma GCC diagnostic pop

#define PNG_STB_MAX_DIM 1024

// `bg` (0xRRGGBB) is what transparent pixels are composited onto. Pass
// PNG_STB_BG_AUTO to pick for contrast: a mostly-dark logo on a transparent
// ground (black-on-nothing) gets `light`, anything else gets `dark`.
#define PNG_STB_BG_AUTO 0xFFFFFFFFu
bool decodePNGStb(const uint8_t* buf, size_t len, uint32_t bg,
                  uint16_t** out, int* out_w, int* out_h,
                  uint32_t dark = 0x000000, uint32_t light = 0xFFFFFF) {
    int w = 0, h = 0, ch = 0;
    if (!stbi_info_from_memory(buf, (int)len, &w, &h, &ch)) return false;
    if (w <= 0 || h <= 0 || w > PNG_STB_MAX_DIM || h > PNG_STB_MAX_DIM) return false;

    uint8_t* rgba = stbi_load_from_memory(buf, (int)len, &w, &h, &ch, 4);
    if (!rgba) return false;

    const int n = w * h;
    if (bg == PNG_STB_BG_AUTO) {
        // Mean luminance of the visible pixels, and how much is see-through.
        uint64_t lum = 0;
        int opaque = 0, clear = 0;
        for (int i = 0; i < n; i++) {
            const uint8_t* p = &rgba[i * 4];
            if (p[3] >= 128) { lum += (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8; opaque++; }
            if (p[3] < 200) clear++;
        }
        const bool see_through = clear > n / 20;
        const int  mean = opaque ? (int)(lum / opaque) : 255;
        bg = (see_through && mean < 96) ? light : dark;
    }

    uint16_t* px = (uint16_t*)heap_caps_malloc((size_t)n * 2, MALLOC_CAP_SPIRAM);
    if (!px) { stbi_image_free(rgba); return false; }

    const int br = (bg >> 16) & 0xFF, bgc = (bg >> 8) & 0xFF, bb = bg & 0xFF;
    for (int i = 0; i < n; i++) {
        const uint8_t* p = &rgba[i * 4];
        const int a = p[3];
        const int r = (p[0] * a + br  * (255 - a)) / 255;
        const int g = (p[1] * a + bgc * (255 - a)) / 255;
        const int b = (p[2] * a + bb  * (255 - a)) / 255;
        px[i] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    }
    stbi_image_free(rgba);
    *out = px;
    *out_w = w;
    *out_h = h;
    return true;
}
