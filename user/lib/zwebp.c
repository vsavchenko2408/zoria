/* WebP для zimage: декодер simplewebp (vendor/simplewebp, BSD-3, на основі libwebp від Google).
 * Окремий файл, бо бібліотека велика й пишеться у своєму стилі; тут лише перехідник. */
#include "../include/zimage.h"
#include <stdlib.h>
#include <string.h>

#define SIMPLEWEBP_DISABLE_STDIO
#define SIMPLEWEBP_IMPLEMENTATION
#include "../../vendor/simplewebp/simplewebp.h"

int zimg_webp_size(const unsigned char* data, long len, int* w, int* h) {
    simplewebp* s = 0;
    if (simplewebp_load_from_memory((void*)data, (size_t)len, 0, &s) != SIMPLEWEBP_NO_ERROR) return -1;
    size_t sw = 0, sh = 0;
    simplewebp_get_dimensions(s, &sw, &sh);
    simplewebp_unload(s);
    *w = (int)sw; *h = (int)sh;
    return 0;
}

int zimg_webp_decode(const unsigned char* data, long len, zimage* out, char* err, int errlen) {
    simplewebp* s = 0;
    simplewebp_error e = simplewebp_load_from_memory((void*)data, (size_t)len, 0, &s);
    if (e != SIMPLEWEBP_NO_ERROR) { if (err && errlen > 0) snprintf(err, (size_t)errlen, "WebP: %s", simplewebp_get_error_text(e)); return -1; }
    size_t w = 0, h = 0;
    simplewebp_get_dimensions(s, &w, &h);
    if (!w || !h || w * h > ZIMG_MAX_PIXELS) { simplewebp_unload(s); if (err && errlen > 0) snprintf(err, (size_t)errlen, "picture is too big"); return -1; }
    unsigned char* rgba = (unsigned char*)malloc(w * h * 4);
    if (!rgba) { simplewebp_unload(s); if (err && errlen > 0) snprintf(err, (size_t)errlen, "not enough memory"); return -1; }
    e = simplewebp_decode(s, rgba, 0);
    simplewebp_unload(s);
    if (e != SIMPLEWEBP_NO_ERROR) { free(rgba); if (err && errlen > 0) snprintf(err, (size_t)errlen, "WebP: %s", simplewebp_get_error_text(e)); return -1; }
    /* RGBA байтами -> 0xAARRGGBB на місці */
    uint32_t* px = (uint32_t*)rgba;
    for (size_t i = 0; i < w * h; ++i) {
        const unsigned char* p = rgba + i * 4;
        px[i] = ((uint32_t)p[3] << 24) | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
    }
    out->w = (int)w; out->h = (int)h; out->px = px;
    return 0;
}
