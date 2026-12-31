/* zimage — PNG (з власним inflate), JPEG (baseline і progressive, Huffman) і GIF (перший кадр).
 * Дані з мережі — чужі, тому кожне читання перевіряє межі; при помилці — повертаємо пояснення. */
#include "../include/zimage.h"

typedef unsigned char u8;

static void zcopy(void* d, const void* s, size_t n) { u8* a = d; const u8* b = s; while (n--) *a++ = *b++; }
static void zfill(void* d, int v, size_t n) { u8* a = d; while (n--) *a++ = (u8)v; }
static void seterr(char* e, int n, const char* m) { if (e && n > 0) snprintf(e, (size_t)n, "%s", m); }

void zimg_free(zimage* img) { if (img->px) free(img->px); img->px = 0; img->w = img->h = 0; }

static int alloc_img(zimage* o, int w, int h) {
    if (w <= 0 || h <= 0 || (long)w * h > ZIMG_MAX_PIXELS) return 0;
    o->px = (uint32_t*)malloc((size_t)w * (size_t)h * 4);
    if (!o->px) return 0;
    o->w = w; o->h = h;
    return 1;
}

/* ============================== inflate (RFC 1951) ============================== */
typedef struct {
    const u8* in; long inlen, inpos;
    uint32_t bitbuf; int bitcnt;
    u8* out; long outlen, outpos;
    int err;
} inflate_s;

typedef struct { short count[16]; short symbol[320]; } huff;

static int ibits(inflate_s* s, int need) {
    long val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->inpos >= s->inlen) { s->err = 1; return 0; }
        val |= (long)s->in[s->inpos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = (uint32_t)(val >> need);
    s->bitcnt -= need;
    return (int)(val & ((1L << need) - 1));
}

static int hdecode(inflate_s* s, const huff* h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; ++len) {
        code |= ibits(s, 1);
        if (s->err) return -1;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    s->err = 1;
    return -1;
}

static int hbuild(huff* h, const short* length, int n) {
    short offs[16];
    for (int len = 0; len <= 15; ++len) h->count[len] = 0;
    for (int sym = 0; sym < n; ++sym) h->count[length[sym]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= 15; ++len) { left <<= 1; left -= h->count[len]; if (left < 0) return -1; }
    offs[1] = 0;
    for (int len = 1; len < 15; ++len) offs[len + 1] = (short)(offs[len] + h->count[len]);
    for (int sym = 0; sym < n; ++sym) if (length[sym]) h->symbol[offs[length[sym]]++] = (short)sym;
    return left;
}

static const short LBASE[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
static const short LEXT[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const short DBASE[30] = {1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const short DEXT[30] = {0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};

static int icodes(inflate_s* s, const huff* lc, const huff* dc) {
    for (;;) {
        int sym = hdecode(s, lc);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (s->outpos >= s->outlen) return -2;
            s->out[s->outpos++] = (u8)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym >= 29) return -1;
            int len = LBASE[sym] + ibits(s, LEXT[sym]);
            int ds = hdecode(s, dc);
            if (ds < 0 || ds >= 30) return -1;
            long dist = DBASE[ds] + ibits(s, DEXT[ds]);
            if (s->err) return -1;
            if (dist > s->outpos) return -1;
            if (s->outpos + len > s->outlen) return -2;
            for (int i = 0; i < len; ++i, ++s->outpos) s->out[s->outpos] = s->out[s->outpos - dist];
        }
    }
}

static int inflate_raw(inflate_s* s) {
    static huff lc, dc;
    int last;
    do {
        last = ibits(s, 1);
        int type = ibits(s, 2);
        if (s->err) return -1;
        if (type == 0) {
            s->bitbuf = 0; s->bitcnt = 0;
            if (s->inpos + 4 > s->inlen) return -1;
            int len = s->in[s->inpos] | (s->in[s->inpos + 1] << 8);
            s->inpos += 4;
            if (s->inpos + len > s->inlen) return -1;
            if (s->outpos + len > s->outlen) return -2;
            zcopy(s->out + s->outpos, s->in + s->inpos, (size_t)len);
            s->inpos += len; s->outpos += len;
        } else if (type == 1) {
            static int fixed_ready = 0;
            static huff flc, fdc;
            if (!fixed_ready) {
                short l[288];
                int i = 0;
                for (; i < 144; ++i) l[i] = 8;
                for (; i < 256; ++i) l[i] = 9;
                for (; i < 280; ++i) l[i] = 7;
                for (; i < 288; ++i) l[i] = 8;
                hbuild(&flc, l, 288);
                for (i = 0; i < 30; ++i) l[i] = 5;
                hbuild(&fdc, l, 30);
                fixed_ready = 1;
            }
            int r = icodes(s, &flc, &fdc);
            if (r) return r;
        } else if (type == 2) {
            static const short order[19] = {16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
            short lengths[320];
            int nlen = ibits(s, 5) + 257, ndist = ibits(s, 5) + 1, ncode = ibits(s, 4) + 4;
            if (s->err || nlen > 286 || ndist > 30) return -1;
            int i = 0;
            for (; i < ncode; ++i) lengths[order[i]] = (short)ibits(s, 3);
            for (; i < 19; ++i) lengths[order[i]] = 0;
            if (hbuild(&lc, lengths, 19) != 0) return -1;
            i = 0;
            while (i < nlen + ndist) {
                int sym = hdecode(s, &lc);
                if (sym < 0) return -1;
                if (sym < 16) lengths[i++] = (short)sym;
                else {
                    int len = 0, rep;
                    if (sym == 16) { if (i == 0) return -1; len = lengths[i - 1]; rep = 3 + ibits(s, 2); }
                    else if (sym == 17) rep = 3 + ibits(s, 3);
                    else rep = 11 + ibits(s, 7);
                    if (i + rep > nlen + ndist) return -1;
                    while (rep--) lengths[i++] = (short)len;
                }
            }
            if (lengths[256] == 0) return -1;
            int e = hbuild(&lc, lengths, nlen);
            if (e < 0 || (e > 0 && nlen - lc.count[0] != 1)) return -1;
            e = hbuild(&dc, lengths + nlen, ndist);
            if (e < 0 || (e > 0 && ndist - dc.count[0] != 1)) return -1;
            int r = icodes(s, &lc, &dc);
            if (r) return r;
        } else return -1;
        if (s->err) return -1;
    } while (!last);
    return 0;
}

/* ============================== PNG ============================== */
static uint32_t be32(const u8* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static int paeth(int a, int b, int c) {
    int p = a + b - c, pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
    return (pa <= pb && pa <= pc) ? a : pb <= pc ? b : c;
}

/* Розфільтрувати рядки одного проходу (w x h), байтів на піксель bpp, у рядку rowbytes. */
static int unfilter(u8* data, int h, long rowbytes, int bpp) {
    u8* prev = 0;
    for (int y = 0; y < h; ++y) {
        u8* row = data + (long)y * (rowbytes + 1);
        int f = row[0];
        u8* p = row + 1;
        for (long i = 0; i < rowbytes; ++i) {
            int a = i >= bpp ? p[i - bpp] : 0, b = prev ? prev[i] : 0, c = (prev && i >= bpp) ? prev[i - bpp] : 0;
            switch (f) {
                case 0: break;
                case 1: p[i] = (u8)(p[i] + a); break;
                case 2: p[i] = (u8)(p[i] + b); break;
                case 3: p[i] = (u8)(p[i] + ((a + b) >> 1)); break;
                case 4: p[i] = (u8)(p[i] + paeth(a, b, c)); break;
                default: return 0;
            }
        }
        prev = p;
    }
    return 1;
}

typedef struct {
    int w, h, depth, ctype, channels;
    u8 pal[256][4]; int npal;
    int trns; int tr, tg, tb;    /* прозорий колір для типів 0 і 2 */
} pnginfo;

static uint32_t png_pixel(const pnginfo* pi, const u8* row, int x) {
    const int d = pi->depth;
    int v[4] = {0, 0, 0, 255}, raw[3] = {0, 0, 0};
    if (d < 8) {
        int bit = x * d;
        int s = (row[bit >> 3] >> (8 - d - (bit & 7))) & ((1 << d) - 1);
        if (pi->ctype == 3) {
            if (s >= pi->npal) return 0xFF000000;
            return ((uint32_t)pi->pal[s][3] << 24) | ((uint32_t)pi->pal[s][0] << 16) | ((uint32_t)pi->pal[s][1] << 8) | pi->pal[s][2];
        }
        raw[0] = s;
        int g = s * 255 / ((1 << d) - 1);
        v[0] = v[1] = v[2] = g;
    } else {
        const int bpc = d / 8;
        const u8* p = row + (long)x * pi->channels * bpc;
        int c[4];
        for (int k = 0; k < pi->channels; ++k) c[k] = bpc == 2 ? (p[k * 2] << 8) | p[k * 2 + 1] : p[k];
        int sh = bpc == 2 ? 8 : 0;
        switch (pi->ctype) {
            case 0: raw[0] = c[0]; v[0] = v[1] = v[2] = c[0] >> sh; break;
            case 2: raw[0] = c[0]; raw[1] = c[1]; raw[2] = c[2]; v[0] = c[0] >> sh; v[1] = c[1] >> sh; v[2] = c[2] >> sh; break;
            case 3:
                if (c[0] >= pi->npal) return 0xFF000000;
                return ((uint32_t)pi->pal[c[0]][3] << 24) | ((uint32_t)pi->pal[c[0]][0] << 16) | ((uint32_t)pi->pal[c[0]][1] << 8) | pi->pal[c[0]][2];
            case 4: v[0] = v[1] = v[2] = c[0] >> sh; v[3] = c[1] >> sh; break;
            case 6: v[0] = c[0] >> sh; v[1] = c[1] >> sh; v[2] = c[2] >> sh; v[3] = c[3] >> sh; break;
        }
    }
    if (pi->trns) {
        if (pi->ctype == 0 && raw[0] == pi->tr) v[3] = 0;
        if (pi->ctype == 2 && raw[0] == pi->tr && raw[1] == pi->tg && raw[2] == pi->tb) v[3] = 0;
    }
    return ((uint32_t)v[3] << 24) | ((uint32_t)v[0] << 16) | ((uint32_t)v[1] << 8) | (uint32_t)v[2];
}

static int png_decode(const u8* d, long len, zimage* out, char* err, int errlen) {
    pnginfo pi;
    zfill(&pi, 0, sizeof pi);
    long p = 8;
    int interlace = 0, have_hdr = 0;
    long idat_total = 0;
    /* 1) пройтися по шматках: заголовок, палітра, прозорість, загальний розмір IDAT */
    while (p + 8 <= len) {
        uint32_t clen = be32(d + p);
        const u8* type = d + p + 4;
        if (clen > (uint32_t)(len - p - 12)) break;
        const u8* c = d + p + 8;
        if (!memcmp(type, "IHDR", 4) && clen >= 13) {
            pi.w = (int)be32(c); pi.h = (int)be32(c + 4); pi.depth = c[8]; pi.ctype = c[9]; interlace = c[12];
            have_hdr = 1;
        } else if (!memcmp(type, "PLTE", 4)) {
            pi.npal = (int)clen / 3; if (pi.npal > 256) pi.npal = 256;
            for (int i = 0; i < pi.npal; ++i) { pi.pal[i][0] = c[i * 3]; pi.pal[i][1] = c[i * 3 + 1]; pi.pal[i][2] = c[i * 3 + 2]; pi.pal[i][3] = 255; }
        } else if (!memcmp(type, "tRNS", 4)) {
            if (pi.ctype == 3) for (uint32_t i = 0; i < clen && i < 256; ++i) pi.pal[i][3] = c[i];
            else if (pi.ctype == 0 && clen >= 2) { pi.trns = 1; pi.tr = (c[0] << 8) | c[1]; }
            else if (pi.ctype == 2 && clen >= 6) { pi.trns = 1; pi.tr = (c[0] << 8) | c[1]; pi.tg = (c[2] << 8) | c[3]; pi.tb = (c[4] << 8) | c[5]; }
        } else if (!memcmp(type, "IDAT", 4)) {
            idat_total += clen;
        } else if (!memcmp(type, "IEND", 4)) break;
        p += 12 + clen;
    }
    if (!have_hdr) { seterr(err, errlen, "PNG: no header"); return -1; }
    switch (pi.ctype) {
        case 0: pi.channels = 1; break; case 2: pi.channels = 3; break; case 3: pi.channels = 1; break;
        case 4: pi.channels = 2; break; case 6: pi.channels = 4; break;
        default: seterr(err, errlen, "PNG: unknown colour type"); return -1;
    }
    if (!(pi.depth == 1 || pi.depth == 2 || pi.depth == 4 || pi.depth == 8 || pi.depth == 16) ||
        ((pi.ctype == 2 || pi.ctype == 4 || pi.ctype == 6) && pi.depth < 8) || (pi.ctype == 3 && pi.depth > 8)) {
        seterr(err, errlen, "PNG: bad bit depth"); return -1;
    }
    if (pi.w <= 0 || pi.h <= 0 || (long)pi.w * pi.h > ZIMG_MAX_PIXELS) { seterr(err, errlen, "PNG: picture too large"); return -1; }
    /* 2) склеїти IDAT */
    u8* z = (u8*)malloc((size_t)idat_total + 1);
    if (!z) { seterr(err, errlen, "out of memory"); return -1; }
    long zl = 0;
    p = 8;
    while (p + 8 <= len) {
        uint32_t clen = be32(d + p);
        if (clen > (uint32_t)(len - p - 12)) break;
        if (!memcmp(d + p + 4, "IDAT", 4)) { zcopy(z + zl, d + p + 8, clen); zl += clen; }
        if (!memcmp(d + p + 4, "IEND", 4)) break;
        p += 12 + clen;
    }
    /* 3) розпакувати */
    const int bitspp = pi.depth * pi.channels, bpp = bitspp < 8 ? 1 : bitspp / 8;
    static const int ax0[7] = {0,4,0,2,0,1,0}, ay0[7] = {0,0,4,0,2,0,1}, adx[7] = {8,8,4,4,2,2,1}, ady[7] = {8,8,8,4,4,2,2};
    long rawsize = 0;
    int passes = interlace ? 7 : 1;
    int pw[7], ph[7];
    for (int k = 0; k < passes; ++k) {
        pw[k] = interlace ? (pi.w - ax0[k] + adx[k] - 1) / adx[k] : pi.w;
        ph[k] = interlace ? (pi.h - ay0[k] + ady[k] - 1) / ady[k] : pi.h;
        if (pw[k] > 0 && ph[k] > 0) rawsize += (long)ph[k] * (((long)pw[k] * bitspp + 7) / 8 + 1);
    }
    u8* raw = (u8*)malloc((size_t)rawsize + 1);
    if (!raw) { free(z); seterr(err, errlen, "out of memory"); return -1; }
    inflate_s s;
    zfill(&s, 0, sizeof s);
    s.in = z + 2; s.inlen = zl - 2; s.out = raw; s.outlen = rawsize;
    int r = zl > 2 ? inflate_raw(&s) : -1;
    free(z);
    if (r == -1 || s.outpos < rawsize) {
        /* Обрізаний файл: показуємо, скільки вдалося (решта — сіре). */
        if (s.outpos <= 0) { free(raw); seterr(err, errlen, "PNG: damaged data"); return -1; }
        zfill(raw + s.outpos, 0, (size_t)(rawsize - s.outpos));
    }
    if (!alloc_img(out, pi.w, pi.h)) { free(raw); seterr(err, errlen, "out of memory"); return -1; }
    long off = 0;
    for (int k = 0; k < passes; ++k) {
        if (pw[k] <= 0 || ph[k] <= 0) continue;
        long rowbytes = ((long)pw[k] * bitspp + 7) / 8;
        if (!unfilter(raw + off, ph[k], rowbytes, bpp)) { /* невідомий фільтр — далі не розбираємо */ }
        for (int y = 0; y < ph[k]; ++y) {
            const u8* row = raw + off + (long)y * (rowbytes + 1) + 1;
            for (int x = 0; x < pw[k]; ++x) {
                int ox = interlace ? ax0[k] + x * adx[k] : x, oy = interlace ? ay0[k] + y * ady[k] : y;
                out->px[(long)oy * pi.w + ox] = png_pixel(&pi, row, x);
            }
        }
        off += (long)ph[k] * (rowbytes + 1);
    }
    free(raw);
    return 0;
}

/* ============================== GIF ============================== */
static int gif_decode(const u8* d, long len, zimage* out, char* err, int errlen) {
    if (len < 13) { seterr(err, errlen, "GIF: too short"); return -1; }
    int sw = d[6] | (d[7] << 8), sh = d[8] | (d[9] << 8), flags = d[10];
    long p = 13;
    uint32_t gpal[256], lpal[256];
    int gsize = 0, transparent = -1;
    if (flags & 0x80) {
        gsize = 2 << (flags & 7);
        if (p + gsize * 3 > len) { seterr(err, errlen, "GIF: damaged"); return -1; }
        for (int i = 0; i < gsize; ++i) gpal[i] = 0xFF000000u | ((uint32_t)d[p + i * 3] << 16) | ((uint32_t)d[p + i * 3 + 1] << 8) | d[p + i * 3 + 2];
        p += gsize * 3;
    }
    if (!alloc_img(out, sw, sh)) { seterr(err, errlen, "GIF: picture too large"); return -1; }
    for (long i = 0; i < (long)sw * sh; ++i) out->px[i] = 0;          /* прозоре тло */
    while (p < len) {
        int b = d[p++];
        if (b == 0x21) {                                                 /* розширення */
            if (p >= len) break;
            int label = d[p++];
            while (p < len) {
                int bl = d[p++];
                if (!bl) break;
                if (label == 0xF9 && bl >= 4 && p + 4 <= len && (d[p] & 1)) transparent = d[p + 3];
                p += bl;
            }
        } else if (b == 0x2C) {                                          /* кадр */
            if (p + 9 > len) break;
            int fx = d[p] | (d[p + 1] << 8), fy = d[p + 2] | (d[p + 3] << 8);
            int fw = d[p + 4] | (d[p + 5] << 8), fh = d[p + 6] | (d[p + 7] << 8), ff = d[p + 8];
            p += 9;
            const uint32_t* pal = gpal;
            int psize = gsize;
            if (ff & 0x80) {
                psize = 2 << (ff & 7);
                if (p + psize * 3 > len) break;
                for (int i = 0; i < psize; ++i) lpal[i] = 0xFF000000u | ((uint32_t)d[p + i * 3] << 16) | ((uint32_t)d[p + i * 3 + 1] << 8) | d[p + i * 3 + 2];
                p += psize * 3;
                pal = lpal;
            }
            const int interlaced = ff & 0x40;
            if (p >= len) break;
            int minbits = d[p++];
            if (minbits < 2 || minbits > 8) { seterr(err, errlen, "GIF: damaged"); return 0; }
            /* LZW */
            static unsigned short prefix[4096];
            static u8 suffix[4096], stack[4097];
            const int clear = 1 << minbits, eoi = clear + 1;
            int codesize = minbits + 1, next = eoi + 1, old = -1, first = 0;
            uint32_t buf = 0; int bits = 0;
            int blockleft = 0;
            long pixel = 0, total = (long)fw * fh;
            int row = 0, pass = 0, col = 0;
            static const int istart[4] = {0, 4, 2, 1}, istep[4] = {8, 8, 4, 2};
            for (int i = 0; i < clear; ++i) { prefix[i] = 0xFFFF; suffix[i] = (u8)i; }
            for (;;) {
                while (bits < codesize) {
                    if (!blockleft) { if (p >= len) goto done; blockleft = d[p++]; if (!blockleft) goto done; }
                    if (p >= len) goto done;
                    buf |= (uint32_t)d[p++] << bits; bits += 8; --blockleft;
                }
                int code = (int)(buf & ((1u << codesize) - 1));
                buf >>= codesize; bits -= codesize;
                if (code == clear) { codesize = minbits + 1; next = eoi + 1; old = -1; continue; }
                if (code == eoi) break;
                int sp = 0, c = code;
                if (old < 0) {
                    if (code >= clear) goto done;
                    stack[sp++] = (u8)code; first = code;
                } else {
                    if (code > next || code >= 4096) goto done;
                    if (code == next) { stack[sp++] = (u8)first; c = old; }
                    while (c >= clear) { if (sp >= 4096) goto done; stack[sp++] = suffix[c]; c = prefix[c]; }
                    stack[sp++] = (u8)c; first = c;
                    if (next < 4096) { prefix[next] = (unsigned short)old; suffix[next] = (u8)first; ++next; }
                    if (next == (1 << codesize) && codesize < 12) ++codesize;
                }
                old = code;
                while (sp > 0 && pixel < total) {
                    int idx = stack[--sp];
                    int x = fx + col, y = fy + row;
                    if (x < sw && y < sh && idx != transparent && idx < psize) out->px[(long)y * sw + x] = pal[idx];
                    ++pixel;
                    if (++col >= fw) {
                        col = 0;
                        if (interlaced) {
                            row += istep[pass];
                            while (row >= fh && pass < 3) { ++pass; row = istart[pass]; }
                        } else ++row;
                    }
                }
                if (pixel >= total) break;
            }
        done:
            return 0;                                                    /* лише перший кадр */
        } else break;
    }
    return 0;
}

/* ============================== JPEG ============================== */
typedef struct {
    u8 bits[17];
    u8 vals[256];
    int mincode[17], maxcode[18], valptr[17];
    u8 fast[512];          /* швидкий пошук для кодів до 9 біт: 255 — немає */
    u8 fastlen[512];
} jhuff;

typedef struct {
    int id, h, v, tq;
    int bw, bh;            /* блоків по ширині/висоті (з доповненням до MCU) */
    short* coef;           /* bw*bh*64 */
    int dc_pred;
    int td, ta;
} jcomp;

typedef struct {
    const u8* d; long len, pos;
    uint32_t buf; int bits; int marker_hit;
    unsigned short q[4][64];
    jhuff dc[4], ac[4];
    jcomp c[4]; int nc;
    int w, h, hmax, vmax, mcux, mcuy;
    int progressive, restart;
    int eobrun;
    int adobe_transform;
} jdec;

static const u8 ZZ[64] = {0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
                          35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63};

static void jbuild(jhuff* h) {
    int code = 0, k = 0;
    for (int i = 0; i < 512; ++i) h->fast[i] = 255;
    for (int l = 1; l <= 16; ++l) {
        h->valptr[l] = k;
        h->mincode[l] = code;
        for (int i = 0; i < h->bits[l]; ++i, ++k, ++code) {
            if (l <= 9) {
                int shift = 9 - l;
                for (int j = 0; j < (1 << shift); ++j) { h->fast[(code << shift) | j] = (u8)k; h->fastlen[(code << shift) | j] = (u8)l; }
            }
        }
        h->maxcode[l] = h->bits[l] ? code - 1 : -1;
        code <<= 1;
    }
    h->maxcode[17] = 0x7fffffff;
}

static void jfill(jdec* j) {
    while (j->bits <= 24) {
        int b = 0;
        if (!j->marker_hit && j->pos < j->len) {
            b = j->d[j->pos];
            if (b == 0xFF) {
                int n = j->pos + 1 < j->len ? j->d[j->pos + 1] : 0xD9;
                if (n == 0) j->pos += 2;
                else { j->marker_hit = 1; b = 0; }
            } else j->pos++;
        }
        j->buf |= (uint32_t)b << (24 - j->bits);
        j->bits += 8;
    }
}
static int jbit(jdec* j) { jfill(j); int r = (int)(j->buf >> 31); j->buf <<= 1; j->bits--; return r; }
static int jgetbits(jdec* j, int n) {
    if (n <= 0 || n > 16) return 0;                  /* пошкоджені дані */
    jfill(j);
    int r = (int)(j->buf >> (32 - n));
    j->buf <<= n; j->bits -= n;
    return r;
}
static int jextend(int v, int n) { if (n <= 0 || n > 16) return 0; return v < (1 << (n - 1)) ? v - (1 << n) + 1 : v; }
static int clamp_dc(int v) { return v < -32767 ? -32767 : v > 32767 ? 32767 : v; }
static int jdecode(jdec* j, const jhuff* h) {
    jfill(j);
    int peek = (int)(j->buf >> 23);
    if (h->fast[peek] != 255) {
        int l = h->fastlen[peek];
        j->buf <<= l; j->bits -= l;
        return h->vals[h->fast[peek]];
    }
    int code = 0;
    for (int l = 1; l <= 16; ++l) {
        code = (code << 1) | jbit(j);
        if (h->maxcode[l] >= 0 && code <= h->maxcode[l] && code >= h->mincode[l])
            return h->vals[h->valptr[l] + code - h->mincode[l]];
    }
    return 0;          /* пошкоджено: далі будуть нулі */
}

static void jreset_bits(jdec* j) { j->buf = 0; j->bits = 0; j->marker_hit = 0; }

/* Пропустити маркер RSTn на межі інтервалу. */
static void jrestart(jdec* j) {
    jreset_bits(j);
    while (j->pos + 1 < j->len) {
        if (j->d[j->pos] == 0xFF && j->d[j->pos + 1] >= 0xD0 && j->d[j->pos + 1] <= 0xD7) { j->pos += 2; break; }
        if (j->d[j->pos] == 0xFF && j->d[j->pos + 1] != 0 && j->d[j->pos + 1] != 0xFF) break;   /* інший маркер */
        j->pos++;
    }
    for (int i = 0; i < j->nc; ++i) j->c[i].dc_pred = 0;
    j->eobrun = 0;
}

static void jblock_baseline(jdec* j, jcomp* c, short* blk) {
    int t = jdecode(j, &j->dc[c->td]);
    int diff = t ? jextend(jgetbits(j, t), t) : 0;
    c->dc_pred = clamp_dc(c->dc_pred + diff);
    blk[0] = (short)c->dc_pred;
    for (int k = 1; k < 64; ) {
        int rs = jdecode(j, &j->ac[c->ta]);
        int r = rs >> 4, s = rs & 15;
        if (!s) { if (rs == 0xF0) { k += 16; continue; } break; }
        k += r;
        if (k > 63) break;
        blk[ZZ[k]] = (short)jextend(jgetbits(j, s), s);
        ++k;
    }
}

static void jblock_prog(jdec* j, jcomp* c, short* blk, int ss, int se, int ah, int al) {
    if (ss == 0) {                                   /* DC */
        if (ah == 0) {
            int t = jdecode(j, &j->dc[c->td]);
            int diff = t ? jextend(jgetbits(j, t), t) : 0;
            c->dc_pred = clamp_dc(c->dc_pred + diff);
            blk[0] = (short)(c->dc_pred * (1 << al));
        } else if (jbit(j)) blk[0] = (short)(blk[0] | (1 << al));
        return;
    }
    if (ah == 0) {                                   /* AC, перший прохід */
        if (j->eobrun) { --j->eobrun; return; }
        for (int k = ss; k <= se; ) {
            int rs = jdecode(j, &j->ac[c->ta]);
            int r = rs >> 4, s = rs & 15;
            if (!s) {
                if (r < 15) { j->eobrun = (1 << r) - 1; if (r) j->eobrun += jgetbits(j, r); break; }
                k += 16;
            } else {
                k += r;
                if (k > 63) break;
                blk[ZZ[k]] = (short)(jextend(jgetbits(j, s), s) * (1 << al));
                ++k;
            }
        }
        return;
    }
    /* AC, уточнення */
    const short bit = (short)(1 << al);
    if (j->eobrun) {
        --j->eobrun;
        for (int k = ss; k <= se; ++k) {
            short* p = &blk[ZZ[k]];
            if (*p && jbit(j) && !(*p & bit)) *p = (short)(*p > 0 ? *p + bit : *p - bit);
        }
        return;
    }
    int k = ss;
    do {
        int rs = jdecode(j, &j->ac[c->ta]);
        int s = rs & 15, r = rs >> 4;
        if (!s) {
            if (r < 15) { j->eobrun = (1 << r) - 1; if (r) j->eobrun += jgetbits(j, r); r = 64; }
        } else s = jbit(j) ? bit : -bit;
        while (k <= se) {
            short* p = &blk[ZZ[k++]];
            if (*p) {
                if (jbit(j) && !(*p & bit)) *p = (short)(*p > 0 ? *p + bit : *p - bit);
            } else {
                if (r == 0) { *p = (short)s; break; }
                --r;
            }
        }
    } while (k <= se);
}

static int jscan(jdec* j, const u8* sos, int sl) {
    int ns = sos[0];
    if (ns < 1 || ns > 4 || sl < 1 + ns * 2 + 3) return 0;
    jcomp* sc[4];
    for (int i = 0; i < ns; ++i) {
        int id = sos[1 + i * 2], t = sos[2 + i * 2];
        sc[i] = 0;
        for (int k = 0; k < j->nc; ++k) if (j->c[k].id == id) sc[i] = &j->c[k];
        if (!sc[i]) return 0;
        sc[i]->td = t >> 4; sc[i]->ta = t & 15;
        if (sc[i]->td > 3 || sc[i]->ta > 3) return 0;
    }
    int ss = sos[1 + ns * 2], se = sos[2 + ns * 2], ah = sos[3 + ns * 2] >> 4, al = sos[3 + ns * 2] & 15;
    if (!j->progressive) { ss = 0; se = 63; ah = al = 0; }
    if (ss > 63 || se > 63 || ss > se || al > 13) return 0;
    for (int i = 0; i < j->nc; ++i) j->c[i].dc_pred = 0;
    j->eobrun = 0;
    jreset_bits(j);
    int count = 0;
    if (ns == 1) {
        /* Один компонент: блоки за власною сіткою компонента (без доповнення до MCU). */
        jcomp* c = sc[0];
        int cw = (j->w * c->h + j->hmax - 1) / j->hmax, ch = (j->h * c->v + j->vmax - 1) / j->vmax;
        int nbx = (cw + 7) / 8, nby = (ch + 7) / 8;
        for (int by = 0; by < nby; ++by)
            for (int bx = 0; bx < nbx; ++bx) {
                if (j->restart && count && count % j->restart == 0) jrestart(j);
                short* blk = c->coef + ((long)by * c->bw + bx) * 64;
                if (j->progressive) jblock_prog(j, c, blk, ss, se, ah, al); else jblock_baseline(j, c, blk);
                ++count;
            }
    } else {
        for (int my = 0; my < j->mcuy; ++my)
            for (int mx = 0; mx < j->mcux; ++mx) {
                if (j->restart && count && count % j->restart == 0) jrestart(j);
                for (int i = 0; i < ns; ++i) {
                    jcomp* c = sc[i];
                    for (int v = 0; v < c->v; ++v)
                        for (int h = 0; h < c->h; ++h) {
                            short* blk = c->coef + ((long)(my * c->v + v) * c->bw + (mx * c->h + h)) * 64;
                            if (j->progressive) jblock_prog(j, c, blk, ss, se, ah, al); else jblock_baseline(j, c, blk);
                        }
                }
                ++count;
            }
    }
    /* Знайти наступний маркер (не RST). */
    while (j->pos + 1 < j->len) {
        if (j->d[j->pos] == 0xFF && j->d[j->pos + 1] != 0 && !(j->d[j->pos + 1] >= 0xD0 && j->d[j->pos + 1] <= 0xD7) && j->d[j->pos + 1] != 0xFF) break;
        j->pos++;
    }
    return 1;
}

static float g_idct[8][8];
static int g_idct_ready = 0;

static void idct8x8(const short* in, const unsigned short* q, u8* out, int stride) {
    float tmp[64], f[64];
    for (int i = 0; i < 64; ++i) f[i] = (float)in[i] * (float)q[i];
    for (int y = 0; y < 8; ++y)             /* рядки */
        for (int x = 0; x < 8; ++x) {
            float s = 0;
            for (int u = 0; u < 8; ++u) s += g_idct[x][u] * f[y * 8 + u];
            tmp[y * 8 + x] = s;
        }
    for (int x = 0; x < 8; ++x)             /* стовпці */
        for (int y = 0; y < 8; ++y) {
            float s = 0;
            for (int v = 0; v < 8; ++v) s += g_idct[y][v] * tmp[v * 8 + x];
            int val = (int)(s + 128.5f);
            out[y * stride + x] = (u8)(val < 0 ? 0 : val > 255 ? 255 : val);
        }
}

static u8 clamp8(int v) { return (u8)(v < 0 ? 0 : v > 255 ? 255 : v); }

static int jpeg_decode(const u8* d, long len, zimage* out, char* err, int errlen) {
    static jdec J;
    jdec* j = &J;
    zfill(j, 0, sizeof *j);
    j->d = d; j->len = len; j->pos = 2;
    j->adobe_transform = -1;
    if (!g_idct_ready) {
        for (int x = 0; x < 8; ++x)
            for (int u = 0; u < 8; ++u)
                g_idct[x][u] = (float)((u == 0 ? 0.70710678 : 1.0) * cos((2 * x + 1) * u * M_PI / 16.0) / 2.0);
        g_idct_ready = 1;
    }
    int have_frame = 0, ok = 1;
    while (j->pos + 4 <= len) {
        if (d[j->pos] != 0xFF) { j->pos++; continue; }
        int m = d[j->pos + 1];
        if (m == 0xFF) { j->pos++; continue; }
        j->pos += 2;
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) continue;
        if (m == 0xD9) break;
        if (j->pos + 2 > len) break;
        int sl = (d[j->pos] << 8) | d[j->pos + 1];
        if (sl < 2 || j->pos + sl > len) { ok = 0; break; }
        const u8* s = d + j->pos + 2;
        int n = sl - 2;
        j->pos += sl;
        if (m == 0xDB) {                                   /* таблиці квантування */
            int p = 0;
            while (p < n) {
                int pq = s[p] >> 4, tq = s[p] & 3;
                ++p;
                for (int i = 0; i < 64 && p < n; ++i) {
                    if (pq && p + 1 >= n) break;
                    int v = pq ? (s[p] << 8) | s[p + 1] : s[p];
                    p += pq ? 2 : 1;
                    j->q[tq][ZZ[i]] = (unsigned short)v;
                }
            }
        } else if (m == 0xC4) {                            /* таблиці Хаффмана */
            int p = 0;
            while (p + 17 <= n) {
                int tc = s[p] >> 4, th = s[p] & 3;
                jhuff* h = tc ? &j->ac[th] : &j->dc[th];
                int total = 0;
                h->bits[0] = 0;
                for (int i = 1; i <= 16; ++i) { h->bits[i] = s[p + i]; total += s[p + i]; }
                p += 17;
                if (total > 256 || p + total > n) { ok = 0; break; }
                for (int i = 0; i < total; ++i) h->vals[i] = s[p + i];
                p += total;
                jbuild(h);
            }
        } else if (m == 0xC0 || m == 0xC1 || m == 0xC2) {  /* кадр */
            if (n < 6) { ok = 0; break; }
            j->progressive = m == 0xC2;
            if (s[0] != 8) { seterr(err, errlen, "JPEG: 12-bit pictures are not supported"); return -1; }
            j->h = (s[1] << 8) | s[2]; j->w = (s[3] << 8) | s[4]; j->nc = s[5];
            if (j->nc != 1 && j->nc != 3) { seterr(err, errlen, "JPEG: CMYK pictures are not supported"); return -1; }
            if (n < 6 + j->nc * 3) { ok = 0; break; }
            if (j->w <= 0 || j->h <= 0 || (long)j->w * j->h > ZIMG_MAX_PIXELS) { seterr(err, errlen, "JPEG: picture too large"); return -1; }
            j->hmax = j->vmax = 1;
            for (int i = 0; i < j->nc; ++i) {
                jcomp* c = &j->c[i];
                c->id = s[6 + i * 3]; c->h = s[7 + i * 3] >> 4; c->v = s[7 + i * 3] & 15; c->tq = s[8 + i * 3] & 3;
                if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4) { ok = 0; break; }
                if (c->h > j->hmax) j->hmax = c->h;
                if (c->v > j->vmax) j->vmax = c->v;
            }
            if (!ok) break;
            j->mcux = (j->w + 8 * j->hmax - 1) / (8 * j->hmax);
            j->mcuy = (j->h + 8 * j->vmax - 1) / (8 * j->vmax);
            for (int i = 0; i < j->nc; ++i) {
                jcomp* c = &j->c[i];
                c->bw = j->mcux * c->h; c->bh = j->mcuy * c->v;
                c->coef = (short*)calloc((size_t)c->bw * c->bh * 64, sizeof(short));
                if (!c->coef) { for (int k = 0; k < i; ++k) free(j->c[k].coef); seterr(err, errlen, "out of memory"); return -1; }
            }
            have_frame = 1;
        } else if (m >= 0xC3 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            seterr(err, errlen, "JPEG: this kind of JPEG is not supported (lossless/arithmetic)");
            return -1;
        } else if (m == 0xDD) {
            if (n >= 2) j->restart = (s[0] << 8) | s[1];
        } else if (m == 0xEE) {
            if (n >= 12 && !memcmp(s, "Adobe", 5)) j->adobe_transform = s[11];
        } else if (m == 0xDA) {
            if (!have_frame) { ok = 0; break; }
            j->pos -= sl; j->pos += sl;              /* дані скану йдуть одразу після заголовка */
            if (!jscan(j, s, n)) { ok = 0; break; }
        }
    }
    if (!have_frame) { seterr(err, errlen, "JPEG: no picture data"); return -1; }
    /* IDCT кожного компонента в площину, потім YCbCr -> RGB */
    u8* plane[4] = {0, 0, 0, 0};
    int pw[4];
    for (int i = 0; i < j->nc; ++i) {
        jcomp* c = &j->c[i];
        pw[i] = c->bw * 8;
        plane[i] = (u8*)malloc((size_t)pw[i] * c->bh * 8);
        if (!plane[i]) { ok = 0; break; }
        for (int by = 0; by < c->bh; ++by)
            for (int bx = 0; bx < c->bw; ++bx)
                idct8x8(c->coef + ((long)by * c->bw + bx) * 64, j->q[c->tq], plane[i] + (long)by * 8 * pw[i] + bx * 8, pw[i]);
        free(c->coef); c->coef = 0;
    }
    if (!plane[j->nc - 1] || !alloc_img(out, j->w, j->h)) {
        for (int i = 0; i < 4; ++i) if (plane[i]) free(plane[i]);
        for (int i = 0; i < j->nc; ++i) if (j->c[i].coef) free(j->c[i].coef);
        seterr(err, errlen, "out of memory"); return -1;
    }
    for (int y = 0; y < j->h; ++y)
        for (int x = 0; x < j->w; ++x) {
            int v[3];
            for (int i = 0; i < j->nc; ++i) {
                jcomp* c = &j->c[i];
                if (c->h == j->hmax && c->v == j->vmax) { v[i] = plane[i][(long)y * pw[i] + x]; continue; }
                /* Колір зменшеної роздільності: плавна (білінійна) інтерполяція між сусідніми відліками,
                 * як "fancy upsampling" у libjpeg — без зубців на межах кольорів. */
                const int dx = 2 * j->hmax, dy = 2 * j->vmax;
                int nx = (2 * x + 1) * c->h - j->hmax, ny = (2 * y + 1) * c->v - j->vmax;
                if (nx < 0) nx = 0;
                if (ny < 0) ny = 0;
                int x0 = nx / dx, fx = nx % dx, y0 = ny / dy, fy = ny % dy;
                const int cw = (j->w * c->h + j->hmax - 1) / j->hmax, chh = (j->h * c->v + j->vmax - 1) / j->vmax;
                int x1 = x0 + 1 < cw ? x0 + 1 : x0, y1 = y0 + 1 < chh ? y0 + 1 : y0;
                const u8* r0 = plane[i] + (long)y0 * pw[i];
                const u8* r1 = plane[i] + (long)y1 * pw[i];
                int top = r0[x0] * (dx - fx) + r0[x1] * fx, bot = r1[x0] * (dx - fx) + r1[x1] * fx;
                v[i] = (top * (dy - fy) + bot * fy + dx * dy / 2) / (dx * dy);
            }
            uint32_t px;
            if (j->nc == 1) px = 0xFF000000u | ((uint32_t)v[0] << 16) | ((uint32_t)v[0] << 8) | (uint32_t)v[0];
            else if (j->adobe_transform == 0) px = 0xFF000000u | ((uint32_t)v[0] << 16) | ((uint32_t)v[1] << 8) | (uint32_t)v[2];
            else {
                int Y = v[0], cb = v[1] - 128, cr = v[2] - 128;
                int r = Y + ((91881 * cr + 32768) >> 16);
                int g = Y - ((22554 * cb + 46802 * cr - 32768) >> 16);
                int b = Y + ((116130 * cb + 32768) >> 16);
                px = 0xFF000000u | ((uint32_t)clamp8(r) << 16) | ((uint32_t)clamp8(g) << 8) | clamp8(b);
            }
            out->px[(long)y * j->w + x] = px;
        }
    for (int i = 0; i < j->nc; ++i) free(plane[i]);
    (void)ok;
    return 0;
}

/* ============================== спільне ============================== */
/* ============================== BMP ============================== */
/* 1/4/8 біт з палітрою (також стиснення RLE4/RLE8), 16/24/32 біт, BI_BITFIELDS; рядки знизу вгору або згори. */
static unsigned le16(const u8* p) { return (unsigned)p[0] | ((unsigned)p[1] << 8); }
static uint32_t le32(const u8* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static int mask_shift(uint32_t m, int* bits) {   /* де починається маска і скільки в ній бітів */
    int s = 0, b = 0;
    if (!m) { *bits = 0; return 0; }
    while (!(m & 1)) { m >>= 1; ++s; }
    while (m & 1) { m >>= 1; ++b; }
    *bits = b;
    return s;
}
static unsigned mask_get(uint32_t v, uint32_t m, int sh, int bits) {
    if (!bits) return 255;
    unsigned x = (v & m) >> sh;
    if (bits >= 8) return x >> (bits - 8);
    return (x * 255u) / ((1u << bits) - 1);
}

static int bmp_decode(const u8* d, long len, zimage* out, char* err, int errlen) {
    if (len < 26) { seterr(err, errlen, "BMP file is truncated"); return -1; }
    const uint32_t off = le32(d + 10), hs = le32(d + 14);
    long w, h;
    unsigned bpp, comp = 0, ncolors = 0;
    if (hs == 12) { w = (long)le16(d + 18); h = (int16_t)le16(d + 20); bpp = le16(d + 24); }   /* старий OS/2 */
    else {
        if (hs < 40 || len < 14 + 40) { seterr(err, errlen, "BMP header is not supported"); return -1; }
        w = (int32_t)le32(d + 18); h = (int32_t)le32(d + 22); bpp = le16(d + 28); comp = le32(d + 30); ncolors = le32(d + 46);
    }
    const int top_down = h < 0;
    if (h < 0) h = -h;
    if (w <= 0 || h <= 0 || w > 32768 || h > 32768) { seterr(err, errlen, "BMP has a bad size"); return -1; }
    uint32_t rm = 0, gm = 0, bm = 0, am = 0;
    if (comp == 3 || comp == 6) {                      /* BI_BITFIELDS / ALPHABITFIELDS */
        const long mp = hs >= 52 ? 14 + 40 : 14 + (long)hs;
        if (mp + 12 > len) { seterr(err, errlen, "BMP file is truncated"); return -1; }
        rm = le32(d + mp); gm = le32(d + mp + 4); bm = le32(d + mp + 8);
        if ((hs >= 56 || comp == 6) && mp + 16 <= len) am = le32(d + mp + 12);
    } else if (bpp == 16) { rm = 0x7C00; gm = 0x03E0; bm = 0x001F; }
    else if (bpp == 32) { rm = 0xFF0000; gm = 0xFF00; bm = 0xFF; am = hs >= 56 ? le32(d + 14 + 52) : 0; }
    if (!((comp == 0 && (bpp == 1 || bpp == 4 || bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32)) ||
          ((comp == 3 || comp == 6) && (bpp == 16 || bpp == 32)) || (comp == 1 && bpp == 8) || (comp == 2 && bpp == 4))) {
        seterr(err, errlen, "this BMP compression is not supported"); return -1;
    }
    /* палітра */
    uint32_t pal[256];
    for (int i = 0; i < 256; ++i) pal[i] = 0xFF000000u;
    if (bpp <= 8) {
        const int entry = hs == 12 ? 3 : 4;
        unsigned n = ncolors && ncolors <= 256 ? ncolors : (1u << bpp);
        const long pp = 14 + (long)hs;
        for (unsigned i = 0; i < n && pp + (long)(i + 1) * entry <= len; ++i) {
            const u8* c = d + pp + (long)i * entry;
            pal[i] = 0xFF000000u | ((uint32_t)c[2] << 16) | ((uint32_t)c[1] << 8) | c[0];
        }
    }
    if (off >= (uint32_t)len) { seterr(err, errlen, "BMP file is truncated"); return -1; }
    if (!alloc_img(out, (int)w, (int)h)) { seterr(err, errlen, "picture is too big"); return -1; }
    uint32_t* px = out->px;
    for (long i = 0; i < w * h; ++i) px[i] = 0xFF000000u;
#define ROWPTR(y) (px + (long)(top_down ? (y) : h - 1 - (y)) * w)
    if (comp == 1 || comp == 2) {                        /* RLE8 / RLE4 */
        long p = off, x = 0, y = 0;
        while (p + 1 < len && y < h) {
            unsigned n = d[p], c = d[p + 1];
            p += 2;
            if (n) {
                uint32_t* r = ROWPTR(y);
                for (unsigned k = 0; k < n && x < w; ++k, ++x)
                    r[x] = pal[comp == 1 ? c : (k & 1 ? c & 15 : c >> 4)];
            } else if (c == 0) { x = 0; ++y; }
            else if (c == 1) break;
            else if (c == 2) { if (p + 1 >= len) break; x += d[p]; y += d[p + 1]; p += 2; }
            else {
                uint32_t* r = ROWPTR(y);
                const long bytes = comp == 1 ? c : (c + 1) / 2;
                for (unsigned k = 0; k < c && p + (comp == 1 ? (long)k : (long)k / 2) < len; ++k, ++x)
                    if (x < w) r[x] = pal[comp == 1 ? d[p + k] : ((k & 1) ? d[p + k / 2] & 15 : d[p + k / 2] >> 4)];
                p += (bytes + 1) & ~1L;
            }
        }
        return 0;
    }
    const long row = ((w * (long)bpp + 31) / 32) * 4;
    int rs, gs, bs, as, rb, gb, bb, ab;
    rs = mask_shift(rm, &rb); gs = mask_shift(gm, &gb); bs = mask_shift(bm, &bb); as = mask_shift(am, &ab);
    int any_alpha = 0;
    for (long y = 0; y < h; ++y) {
        const long ro = off + (long)(h - 1 - y) * row;   /* у файлі рядок y=0 — нижній (якщо не top_down) */
        const long src = top_down ? off + y * row : ro;
        uint32_t* r = px + y * w;
        if (src + row > len) break;                       /* обрізаний файл — решта чорна */
        const u8* s = d + src;
        for (long x = 0; x < w; ++x) {
            uint32_t v;
            switch (bpp) {
            case 1: r[x] = pal[(s[x >> 3] >> (7 - (x & 7))) & 1]; continue;
            case 4: r[x] = pal[(x & 1) ? s[x >> 1] & 15 : s[x >> 1] >> 4]; continue;
            case 8: r[x] = pal[s[x]]; continue;
            case 24: r[x] = 0xFF000000u | ((uint32_t)s[x * 3 + 2] << 16) | ((uint32_t)s[x * 3 + 1] << 8) | s[x * 3]; continue;
            case 16: v = le16(s + x * 2); break;
            default: v = le32(s + x * 4); break;
            }
            unsigned a = ab ? mask_get(v, am, as, ab) : 255;
            if (ab && a) any_alpha = 1;
            r[x] = ((uint32_t)a << 24) | (mask_get(v, rm, rs, rb) << 16) | (mask_get(v, gm, gs, gb) << 8) | mask_get(v, bm, bs, bb);
        }
    }
    if (ab && !any_alpha) for (long i = 0; i < w * h; ++i) px[i] |= 0xFF000000u;   /* альфа вся 0 — значить, її не використовували */
#undef ROWPTR
    return 0;
}

int zimg_webp_decode(const unsigned char* data, long len, zimage* out, char* err, int errlen);   /* zwebp.c */
int zimg_webp_size(const unsigned char* data, long len, int* w, int* h);

int zimg_size(const unsigned char* d, long len, int* w, int* h) {
    if (len >= 24 && !memcmp(d, "\x89PNG", 4)) { *w = (int)be32(d + 16); *h = (int)be32(d + 20); return 0; }
    if (len >= 10 && !memcmp(d, "GIF8", 4)) { *w = d[6] | (d[7] << 8); *h = d[8] | (d[9] << 8); return 0; }
    if (len >= 26 && d[0] == 'B' && d[1] == 'M') {
        if (le32(d + 14) == 12) { *w = (int)le16(d + 18); *h = (int16_t)le16(d + 20); }
        else { *w = (int32_t)le32(d + 18); *h = (int32_t)le32(d + 22); }
        if (*h < 0) *h = -*h;
        return 0;
    }
    if (len >= 16 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)) return zimg_webp_size(d, len, w, h);
    if (len >= 4 && d[0] == 0xFF && d[1] == 0xD8) {
        long p = 2;
        while (p + 9 < len) {
            if (d[p] != 0xFF) { ++p; continue; }
            int m = d[p + 1];
            if (m == 0xFF) { ++p; continue; }
            if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) { p += 2; continue; }
            int sl = (d[p + 2] << 8) | d[p + 3];
            if (m == 0xC0 || m == 0xC1 || m == 0xC2) { *h = (d[p + 5] << 8) | d[p + 6]; *w = (d[p + 7] << 8) | d[p + 8]; return 0; }
            p += 2 + sl;
        }
    }
    return -1;
}

int zimg_decode(const unsigned char* data, long len, zimage* out, char* err, int errlen) {
    out->w = out->h = 0; out->px = 0;
    if (len >= 8 && !memcmp(data, "\x89PNG\r\n\x1a\n", 8)) return png_decode(data, len, out, err, errlen);
    if (len >= 6 && (!memcmp(data, "GIF87a", 6) || !memcmp(data, "GIF89a", 6))) return gif_decode(data, len, out, err, errlen);
    if (len >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) return jpeg_decode(data, len, out, err, errlen);
    if (len >= 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WEBP", 4)) return zimg_webp_decode(data, len, out, err, errlen);
    if (len >= 2 && data[0] == 'B' && data[1] == 'M') return bmp_decode(data, len, out, err, errlen);
    if (len >= 5 && (!memcmp(data, "<svg", 4) || !memcmp(data, "<?xml", 5))) { seterr(err, errlen, "SVG pictures are not supported"); return -1; }
    if (len >= 4 && data[0] == 0 && data[1] == 5 && data[2] == 0x16 && data[3] == 7) {   /* AppleDouble */
        seterr(err, errlen, "macOS service file (._name), not a picture"); return -1;
    }
    seterr(err, errlen, "unknown picture format");
    return -1;
}

int zimg_scale(const zimage* src, zimage* dst, int w, int h) {
    if (!alloc_img(dst, w, h)) return -1;
    for (int y = 0; y < h; ++y) {
        int sy0 = (int)((long)y * src->h / h), sy1 = (int)((long)(y + 1) * src->h / h);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (int x = 0; x < w; ++x) {
            int sx0 = (int)((long)x * src->w / w), sx1 = (int)((long)(x + 1) * src->w / w);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            /* Середнє з урахуванням прозорості (колір множиться на альфу). */
            unsigned long a = 0, r = 0, g = 0, b = 0, n = 0;
            for (int yy = sy0; yy < sy1; ++yy)
                for (int xx = sx0; xx < sx1; ++xx) {
                    uint32_t p = src->px[(long)yy * src->w + xx];
                    unsigned pa = p >> 24;
                    a += pa; r += ((p >> 16) & 255) * pa; g += ((p >> 8) & 255) * pa; b += (p & 255) * pa; ++n;
                }
            uint32_t o = 0;
            if (a) o = ((uint32_t)(a / n) << 24) | ((uint32_t)(r / a) << 16) | ((uint32_t)(g / a) << 8) | (uint32_t)(b / a);
            dst->px[(long)y * w + x] = o;
        }
    }
    return 0;
}

/* EXIF Orientation (тег 0x0112) з блоку APP1 "Exif" у JPEG. */
int zimg_orientation(const unsigned char* d, long len) {
    if (len < 4 || d[0] != 0xFF || d[1] != 0xD8) return 1;
    long p = 2;
    while (p + 4 <= len && d[p] == 0xFF) {
        const int m = d[p + 1];
        const long sl = ((long)d[p + 2] << 8) | d[p + 3];
        if (m == 0xDA || sl < 2) break;                     /* далі вже дані картинки */
        if (m == 0xE1 && sl >= 16 && p + 2 + sl <= len && !memcmp(d + p + 4, "Exif\0\0", 6)) {
            const u8* t = d + p + 10;
            const long tl = sl - 8;
            const int le = t[0] == 'I';
            #define G16(o) (le ? (unsigned)(t[o] | t[(o) + 1] << 8) : (unsigned)(t[o] << 8 | t[(o) + 1]))
            #define G32(o) (le ? ((uint32_t)G16(o) | (uint32_t)G16((o) + 2) << 16) : ((uint32_t)G16(o) << 16 | G16((o) + 2)))
            if (tl < 8) return 1;
            const uint32_t ifd = G32(4);
            if (ifd + 2 > (uint32_t)tl) return 1;
            const unsigned n = G16(ifd);
            for (unsigned i = 0; i < n; ++i) {
                const uint32_t e = ifd + 2 + i * 12;
                if (e + 12 > (uint32_t)tl) break;
                if (G16(e) == 0x0112) { const unsigned v = G16(e + 8); return v >= 1 && v <= 8 ? (int)v : 1; }
            }
            #undef G16
            #undef G32
            return 1;
        }
        p += 2 + sl;
    }
    return 1;
}
