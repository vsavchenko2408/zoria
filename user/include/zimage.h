/* zimage — розпакування картинок PNG, JPEG (звичайний і прогресивний), GIF (перший кадр), BMP і WebP. */
#ifndef ZIMAGE_H
#define ZIMAGE_H
#include "zoria.h"

typedef struct {
    int w, h;
    uint32_t* px;      /* 0xAARRGGBB, рядок за рядком; AA = 255 — непрозорий */
} zimage;

#define ZIMG_MAX_PIXELS (16 * 1024 * 1024)

/* 0 — успіх; інакше пояснення в err. Тип визначається за вмістом. */
int  zimg_decode(const unsigned char* data, long len, zimage* out, char* err, int errlen);
/* Лише розмір (швидко, без розпакування). 0 — успіх. */
int  zimg_size(const unsigned char* data, long len, int* w, int* h);
void zimg_free(zimage* img);
/* Як повернута фотографія (EXIF Orientation у JPEG): 1 — як є, 3 — 180°, 6 — 90° за год. стр., 8 — 90° проти. */
int  zimg_orientation(const unsigned char* data, long len);
/* Зменшити до w x h усередненням (для збільшення — найближчий піксель). 0 — успіх. */
int  zimg_scale(const zimage* src, zimage* dst, int w, int h);

#endif
