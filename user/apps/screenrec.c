/* screenrec — запис екрана у відео MOV (Motion JPEG + звук PCM з мікрофона).
 * Запускає ядро з панелі знімків (Win+Shift+5):
 *   screenrec X Y W H FPS MIC POINTER HALF FILE.mov
 * Кадри бере системним викликом screen_grab (лише поки триває запис, який почав користувач),
 * зупиняється, коли користувач натисне червону кнопку на верхній панелі.
 * Формат відкривається в QuickTime (macOS), VLC, у браузерах і в Linux.
 *
 * JPEG: базовий (ISO/IEC 10918-1), YCbCr 4:2:0, таблиці квантування й Хаффмана з додатка K
 * стандарту; колір, DCT і квантування — SSE2 (є в кожному x86-64), по 8 чисел за раз.
 * MOV: QuickTime File Format (ftyp, mdat, moov з таблицями кадрів наприкінці). */
#ifdef HOST_TEST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#else
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zoria.h>
#endif
#include <emmintrin.h>

/* ---------------------------------------------------------------- JPEG ---- */
static const unsigned char kZigzag[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
static const unsigned char kQLuma[64] = {
    16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
static const unsigned char kQChroma[64] = {
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};
static const unsigned char kDcLumaBits[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const unsigned char kDcChromaBits[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const unsigned char kDcVals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const unsigned char kAcLumaBits[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
static const unsigned char kAcLumaVals[162] = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,
    0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,
    0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,
    0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
    0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa};
static const unsigned char kAcChromaBits[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
static const unsigned char kAcChromaVals[162] = {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,
    0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
    0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,
    0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,
    0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
    0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa};

typedef struct { unsigned short code[256]; unsigned char len[256]; } Huff;
static Huff hdl, hdc, hal, hac;
static unsigned char qtab[2][64];          /* у природному порядку */
static short qmul[2][64] __attribute__((aligned(16)));    /* 4096 / Q, порядок u*8+v (так виходить з DCT) */
static short qbias[2][64] __attribute__((aligned(16)));   /* 8 * Q — половина кроку, для округлення */
static unsigned char zzpos[64];                           /* місце u*8+v -> номер у зигзагу */
static unsigned char zzsrc[64];                           /* номер у зигзагу -> місце u*8+v */

static void build_huff(Huff* h, const unsigned char* bits, const unsigned char* vals) {
    int code = 0, k = 0;
    for (int l = 1; l <= 16; ++l) {
        for (int i = 0; i < bits[l - 1]; ++i) { h->code[vals[k]] = (unsigned short)code; h->len[vals[k]] = (unsigned char)l; ++k; ++code; }
        code <<= 1;
    }
}

static void jpeg_init(int quality) {
    build_huff(&hdl, kDcLumaBits, kDcVals);
    build_huff(&hdc, kDcChromaBits, kDcVals);
    build_huff(&hal, kAcLumaBits, kAcLumaVals);
    build_huff(&hac, kAcChromaBits, kAcChromaVals);
    const int scale = quality < 50 ? 5000 / quality : 200 - quality * 2;
    for (int i = 0; i < 64; ++i) {
        int a = (kQLuma[i] * scale + 50) / 100, b = (kQChroma[i] * scale + 50) / 100;
        qtab[0][i] = (unsigned char)(a < 1 ? 1 : a > 255 ? 255 : a);
        qtab[1][i] = (unsigned char)(b < 1 ? 1 : b > 255 ? 255 : b);
        const int at = (i & 7) * 8 + (i >> 3);                     /* i = v*8+u */
        for (int t = 0; t < 2; ++t) {                              /* коефіцієнт після DCT — у 16 разів більший */
            qmul[t][at] = (short)((4096 + qtab[t][i] / 2) / qtab[t][i]);
            qbias[t][at] = (short)(8 * qtab[t][i]);
        }
    }
    for (int k = 0; k < 64; ++k) {
        const int at = (kZigzag[k] & 7) * 8 + (kZigzag[k] >> 3);
        zzsrc[k] = (unsigned char)at;
        zzpos[at] = (unsigned char)k;
    }
}

/* Вихідний буфер одного кадру. */
static unsigned char* jbuf;
static long jlen, jcap;
static unsigned long long bitbuf;
static int bitcnt;

static void jbyte(int b) { if (jlen < jcap) jbuf[jlen] = (unsigned char)b; ++jlen; }
static void jword(int w) { jbyte(w >> 8); jbyte(w & 255); }
/* Біти збираємо в 64-бітному числі й віддаємо по 4 байти; після байта 0xFF стандарт вимагає 0. */
static inline void putbits(unsigned int code, int len) {
    bitbuf = (bitbuf << len) | (code & ((1u << len) - 1));
    bitcnt += len;
    if (bitcnt < 32) return;
    bitcnt -= 32;
    const unsigned int w = (unsigned int)(bitbuf >> bitcnt), inv = ~w;
    if (!((inv - 0x01010101u) & w & 0x80808080u) && jlen + 4 <= jcap) {
        const unsigned int be = __builtin_bswap32(w);
        __builtin_memcpy(jbuf + jlen, &be, 4);
        jlen += 4;
        return;
    }
    for (int k = 24; k >= 0; k -= 8) { const int b = (int)((w >> k) & 255); jbyte(b); if (b == 0xFF) jbyte(0); }
}
static void endbits(void) {                                        /* добити одиницями до байта */
    if (bitcnt & 7) putbits(0x7F, 8 - (bitcnt & 7));
    while (bitcnt >= 8) { bitcnt -= 8; const int b = (int)((bitbuf >> bitcnt) & 255); jbyte(b); if (b == 0xFF) jbyte(0); }
}

/* Одновимірне DCT над 8 стовпцями відразу. Множники: cos(k*pi/16) / 2 * 4096 (ортонормоване перетворення). */
#define C1 2009
#define C2 1892
#define C3 1703
#define C4 1448
#define C5 1138
#define C6 784
#define C7 400
static inline __m128i mul2(__m128i a, __m128i b, int ca, int cb, int shift) {        /* (a*ca + b*cb) >> shift */
    const __m128i c = _mm_set1_epi32((int)(((unsigned)cb << 16) | ((unsigned)ca & 0xFFFF)));
    const __m128i r = _mm_set1_epi32(1 << (shift - 1));
    const __m128i lo = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(a, b), c), r), shift);
    const __m128i hi = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(a, b), c), r), shift);
    return _mm_packs_epi32(lo, hi);
}
static inline __m128i mul4(__m128i a, __m128i b, __m128i d, __m128i e, int ca, int cb, int cd, int ce, int shift) {
    const __m128i c0 = _mm_set1_epi32((int)(((unsigned)cb << 16) | ((unsigned)ca & 0xFFFF)));
    const __m128i c1 = _mm_set1_epi32((int)(((unsigned)ce << 16) | ((unsigned)cd & 0xFFFF)));
    const __m128i r = _mm_set1_epi32(1 << (shift - 1));
    const __m128i lo = _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(a, b), c0), _mm_madd_epi16(_mm_unpacklo_epi16(d, e), c1));
    const __m128i hi = _mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(a, b), c0), _mm_madd_epi16(_mm_unpackhi_epi16(d, e), c1));
    return _mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(lo, r), shift), _mm_srai_epi32(_mm_add_epi32(hi, r), shift));
}
static inline void dct8(__m128i* x, int shift) {
    const __m128i a0 = _mm_add_epi16(x[0], x[7]), b0 = _mm_sub_epi16(x[0], x[7]);
    const __m128i a1 = _mm_add_epi16(x[1], x[6]), b1 = _mm_sub_epi16(x[1], x[6]);
    const __m128i a2 = _mm_add_epi16(x[2], x[5]), b2 = _mm_sub_epi16(x[2], x[5]);
    const __m128i a3 = _mm_add_epi16(x[3], x[4]), b3 = _mm_sub_epi16(x[3], x[4]);
    x[0] = mul4(a0, a1, a2, a3, C4, C4, C4, C4, shift);
    x[4] = mul4(a0, a1, a2, a3, C4, -C4, -C4, C4, shift);
    const __m128i e2 = _mm_sub_epi16(a0, a3), e3 = _mm_sub_epi16(a1, a2);
    x[2] = mul2(e2, e3, C2, C6, shift);
    x[6] = mul2(e2, e3, C6, -C2, shift);
    x[1] = mul4(b0, b1, b2, b3, C1, C3, C5, C7, shift);
    x[3] = mul4(b0, b1, b2, b3, C3, -C7, -C1, -C5, shift);
    x[5] = mul4(b0, b1, b2, b3, C5, -C1, C7, C3, shift);
    x[7] = mul4(b0, b1, b2, b3, C7, -C5, C3, -C1, shift);
}
static inline void transpose8(__m128i* x) {
    const __m128i a0 = _mm_unpacklo_epi16(x[0], x[1]), a1 = _mm_unpackhi_epi16(x[0], x[1]);
    const __m128i a2 = _mm_unpacklo_epi16(x[2], x[3]), a3 = _mm_unpackhi_epi16(x[2], x[3]);
    const __m128i a4 = _mm_unpacklo_epi16(x[4], x[5]), a5 = _mm_unpackhi_epi16(x[4], x[5]);
    const __m128i a6 = _mm_unpacklo_epi16(x[6], x[7]), a7 = _mm_unpackhi_epi16(x[6], x[7]);
    const __m128i b0 = _mm_unpacklo_epi32(a0, a2), b1 = _mm_unpackhi_epi32(a0, a2);
    const __m128i b2 = _mm_unpacklo_epi32(a1, a3), b3 = _mm_unpackhi_epi32(a1, a3);
    const __m128i b4 = _mm_unpacklo_epi32(a4, a6), b5 = _mm_unpackhi_epi32(a4, a6);
    const __m128i b6 = _mm_unpacklo_epi32(a5, a7), b7 = _mm_unpackhi_epi32(a5, a7);
    x[0] = _mm_unpacklo_epi64(b0, b4); x[1] = _mm_unpackhi_epi64(b0, b4);
    x[2] = _mm_unpacklo_epi64(b1, b5); x[3] = _mm_unpackhi_epi64(b1, b5);
    x[4] = _mm_unpacklo_epi64(b2, b6); x[5] = _mm_unpackhi_epi64(b2, b6);
    x[6] = _mm_unpacklo_epi64(b3, b7); x[7] = _mm_unpackhi_epi64(b3, b7);
}

static void encode_block(const short* px, int stride, int t, int* dc_prev, const Huff* dc, const Huff* ac) {
    __m128i x[8];
    short coef[64] __attribute__((aligned(16)));                   /* порядок u*8+v */
    for (int i = 0; i < 8; ++i) x[i] = _mm_loadu_si128((const __m128i*)(px + i * stride));
    dct8(x, 8);                                                    /* стовпці; результат у 16 разів більший */
    transpose8(x);
    dct8(x, 12);                                                   /* рядки; множник 16 лишається */
    const __m128i zero = _mm_setzero_si128();
    unsigned long long nz = 0;                                     /* де ненульові коефіцієнти */
    for (int i = 0; i < 8; ++i) {
        const __m128i sign = _mm_srai_epi16(x[i], 15);
        __m128i v = _mm_sub_epi16(_mm_xor_si128(x[i], sign), sign);
        v = _mm_mulhi_epu16(_mm_add_epi16(v, _mm_load_si128((const __m128i*)qbias[t] + i)), _mm_load_si128((const __m128i*)qmul[t] + i));
        v = _mm_sub_epi16(_mm_xor_si128(v, sign), sign);
        _mm_store_si128((__m128i*)coef + i, v);
        const unsigned m = (unsigned)_mm_movemask_epi8(_mm_packs_epi16(_mm_cmpeq_epi16(v, zero), zero)) & 255;
        nz |= (unsigned long long)(m ^ 255) << (i * 8);
    }
    /* DC: різниця з попереднім блоком тієї ж компоненти. */
    const int diff = coef[0] - *dc_prev;
    *dc_prev = coef[0];
    const int nb = diff ? 32 - __builtin_clz((unsigned)(diff < 0 ? -diff : diff)) : 0;
    putbits(dc->code[nb], dc->len[nb]);
    if (nb) putbits((unsigned)(diff < 0 ? diff - 1 : diff), nb);
    /* AC: лише ненульові, у порядку зигзагу. */
    nz &= ~1ull;
    unsigned long long zz = 0;
    while (nz) { zz |= 1ull << zzpos[__builtin_ctzll(nz)]; nz &= nz - 1; }
    int last = 0;
    while (zz) {
        const int k = __builtin_ctzll(zz);
        zz &= zz - 1;
        int run = k - last - 1;
        last = k;
        while (run > 15) { putbits(ac->code[0xF0], ac->len[0xF0]); run -= 16; }
        const int c = coef[zzsrc[k]];
        const int n = 32 - __builtin_clz((unsigned)(c < 0 ? -c : c));
        const int sym = (run << 4) | n;
        putbits(ac->code[sym], ac->len[sym]);
        putbits((unsigned)(c < 0 ? c - 1 : c), n);
    }
    if (last != 63) putbits(ac->code[0], ac->len[0]);              /* кінець блоку */
}

static void write_dht(int cls_id, const unsigned char* bits, const unsigned char* vals, int nvals) {
    jword(0xFFC4); jword(2 + 1 + 16 + nvals); jbyte(cls_id);
    for (int i = 0; i < 16; ++i) jbyte(bits[i]);
    for (int i = 0; i < nvals; ++i) jbyte(vals[i]);
}

/* Кадр 0x00RRGGBB (w*h, w і h кратні 16) -> JPEG у jbuf. Повертає розмір.
 * Кожен макроблок 16x16 кодується окремо: після нього — маркер RST (інтервал перезапуску = 1),
 * тож його байти не залежать від сусідів. Незмінені макроблоки беремо готовими з минулого кадру —
 * на звичайному робочому столі (рухається лише курсор і одне вікно) це в рази швидше. */
static unsigned char* pool[2];              /* закодовані макроблоки: поточний і минулий кадр */
static long pool_cap, pool_len;
static int pool_cur;
static long* mcu_off[2];
static int* mcu_len[2];
static int have_prev;

static int cache_init(int w, int h) {
    const long n = (long)(w / 16) * (h / 16);
    pool_cap = (long)w * h * 2 + 65536;
    for (int i = 0; i < 2; ++i) {
        pool[i] = (unsigned char*)malloc((size_t)pool_cap);
        mcu_off[i] = (long*)malloc((size_t)n * sizeof(long));
        mcu_len[i] = (int*)malloc((size_t)n * sizeof(int));
        if (!pool[i] || !mcu_off[i] || !mcu_len[i]) return 0;
    }
    return 1;
}

/* 4 + 4 числа, у яких сусідні пари треба скласти: [a0+a1, a2+a3, b0+b1, b2+b3]. */
static inline __m128i pair_sum(__m128i a, __m128i b) {
    const __m128 fa = _mm_castsi128_ps(a), fb = _mm_castsi128_ps(b);
    return _mm_add_epi32(_mm_castps_si128(_mm_shuffle_ps(fa, fb, 0x88)), _mm_castps_si128(_mm_shuffle_ps(fa, fb, 0xDD)));
}

static void encode_mcu(const uint32_t* rgb, int w, int mx, int my) {
    short Y[256] __attribute__((aligned(16))), cb[64] __attribute__((aligned(16))), cr[64] __attribute__((aligned(16)));
    const __m128i zero = _mm_setzero_si128(), k128 = _mm_set1_epi16(128);
    const __m128i cy = _mm_setr_epi16(29, 150, 77, 0, 29, 150, 77, 0);           /* байти пікселя: B, G, R, 0 */
    const __m128i ccb = _mm_setr_epi16(128, -85, -43, 0, 128, -85, -43, 0);
    const __m128i ccr = _mm_setr_epi16(-21, -107, 128, 0, -21, -107, 128, 0);
    for (int y = 0; y < 16; y += 2) {
        __m128i sum[4];                                            /* суми пікселів 2x2 для кольору */
        for (int r = 0; r < 2; ++r) {
            const uint32_t* row = rgb + (long)(my + y + r) * w + mx;
            __m128i luma[4];
            for (int k = 0; k < 4; ++k) {
                const __m128i p = _mm_loadu_si128((const __m128i*)(row + k * 4));
                const __m128i lo = _mm_unpacklo_epi8(p, zero), hi = _mm_unpackhi_epi8(p, zero);
                luma[k] = _mm_srli_epi32(pair_sum(_mm_madd_epi16(lo, cy), _mm_madd_epi16(hi, cy)), 8);
                const __m128i s = _mm_add_epi16(_mm_unpacklo_epi64(lo, hi), _mm_unpackhi_epi64(lo, hi));
                sum[k] = r ? _mm_add_epi16(sum[k], s) : s;
            }
            short* o = Y + (y + r) * 16;
            _mm_store_si128((__m128i*)o, _mm_sub_epi16(_mm_packs_epi32(luma[0], luma[1]), k128));
            _mm_store_si128((__m128i*)(o + 8), _mm_sub_epi16(_mm_packs_epi32(luma[2], luma[3]), k128));
        }
        const __m128i b0 = pair_sum(_mm_madd_epi16(sum[0], ccb), _mm_madd_epi16(sum[1], ccb));
        const __m128i b1 = pair_sum(_mm_madd_epi16(sum[2], ccb), _mm_madd_epi16(sum[3], ccb));
        const __m128i r0 = pair_sum(_mm_madd_epi16(sum[0], ccr), _mm_madd_epi16(sum[1], ccr));
        const __m128i r1 = pair_sum(_mm_madd_epi16(sum[2], ccr), _mm_madd_epi16(sum[3], ccr));
        _mm_store_si128((__m128i*)(cb + y * 4), _mm_packs_epi32(_mm_srai_epi32(b0, 10), _mm_srai_epi32(b1, 10)));   /* /4 /256 */
        _mm_store_si128((__m128i*)(cr + y * 4), _mm_packs_epi32(_mm_srai_epi32(r0, 10), _mm_srai_epi32(r1, 10)));
    }
    int dy = 0, dcb = 0, dcr = 0;                                  /* після RST передбачення DC з нуля */
    bitbuf = 0; bitcnt = 0;
    for (int k = 0; k < 4; ++k) encode_block(Y + (k >> 1) * 128 + (k & 1) * 8, 16, 0, &dy, &hdl, &hal);
    encode_block(cb, 8, 1, &dcb, &hdc, &hac);
    encode_block(cr, 8, 1, &dcr, &hdc, &hac);
    endbits();
}

static int block_same(const uint32_t* a, const uint32_t* b, int w, int mx, int my) {
    for (int y = 0; y < 16; ++y) {
        const __m128i* p = (const __m128i*)(a + (long)(my + y) * w + mx);
        const __m128i* q = (const __m128i*)(b + (long)(my + y) * w + mx);
        __m128i d = _mm_xor_si128(_mm_loadu_si128(p), _mm_loadu_si128(q));
        for (int k = 1; k < 4; ++k) d = _mm_or_si128(d, _mm_xor_si128(_mm_loadu_si128(p + k), _mm_loadu_si128(q + k)));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(d, _mm_setzero_si128())) != 0xFFFF) return 0;
    }
    return 1;
}

/* prev — минулий закодований кадр того самого розміру (лежить у того, хто викликає). */
static long jpeg_encode(const uint32_t* rgb, const uint32_t* prev, int w, int h, void (*pump)(void)) {
    const int cur = pool_cur, old = 1 - cur;
    unsigned char* const out = jbuf;
    const long out_cap = jcap;
    /* 1. Макроблоки — у пул поточного кадру. */
    pool_len = 0;
    int idx = 0;
    for (int my = 0; my < h; my += 16) {
        for (int mx = 0; mx < w; mx += 16, ++idx) {
            if (have_prev && block_same(rgb, prev, w, mx, my) && pool_len + mcu_len[old][idx] <= pool_cap) {
                memcpy(pool[cur] + pool_len, pool[old] + mcu_off[old][idx], (size_t)mcu_len[old][idx]);
                mcu_off[cur][idx] = pool_len;
                mcu_len[cur][idx] = mcu_len[old][idx];
                pool_len += mcu_len[old][idx];
                continue;
            }
            jbuf = pool[cur] + pool_len; jlen = 0; jcap = pool_cap - pool_len;
            encode_mcu(rgb, w, mx, my);
            if (jlen > jcap) jlen = jcap;                          /* переповнення — кадр буде битий, але без вильоту */
            mcu_off[cur][idx] = pool_len;
            mcu_len[cur][idx] = (int)jlen;
            pool_len += jlen;
        }
        if (pump && (my & 255) == 240) pump();                     /* не загубити звук з мікрофона */
    }
    have_prev = 1;
    pool_cur = old;
    /* 2. Заголовки + макроблоки з маркерами RST. */
    jbuf = out; jcap = out_cap; jlen = 0; bitbuf = 0; bitcnt = 0;
    jword(0xFFD8);                                                 /* SOI */
    for (int t = 0; t < 2; ++t) {                                  /* DQT */
        jword(0xFFDB); jword(67); jbyte(t);
        for (int i = 0; i < 64; ++i) jbyte(qtab[t][kZigzag[i]]);
    }
    jword(0xFFC0); jword(17); jbyte(8); jword(h); jword(w); jbyte(3);   /* SOF0 */
    jbyte(1); jbyte(0x22); jbyte(0);
    jbyte(2); jbyte(0x11); jbyte(1);
    jbyte(3); jbyte(0x11); jbyte(1);
    write_dht(0x00, kDcLumaBits, kDcVals, 12);
    write_dht(0x10, kAcLumaBits, kAcLumaVals, 162);
    write_dht(0x01, kDcChromaBits, kDcVals, 12);
    write_dht(0x11, kAcChromaBits, kAcChromaVals, 162);
    jword(0xFFDD); jword(4); jword(1);                             /* DRI: перезапуск після кожного макроблока */
    jword(0xFFDA); jword(12); jbyte(3);                            /* SOS */
    jbyte(1); jbyte(0x00); jbyte(2); jbyte(0x11); jbyte(3); jbyte(0x11);
    jbyte(0); jbyte(63); jbyte(0);
    const int total = idx;
    for (int i = 0; i < total; ++i) {
        const int n = mcu_len[cur][i];
        if (jlen + n + 4 <= jcap) memcpy(jbuf + jlen, pool[cur] + mcu_off[cur][i], (size_t)n);
        jlen += n;
        if (i + 1 < total) { jbyte(0xFF); jbyte(0xD0 + (i & 7)); } /* RSTn */
    }
    jword(0xFFD9);                                                 /* EOI */
    return jlen;
}

/* ---------------------------------------------------------------- MOV ---- */
static FILE* out;
static long long fpos;                         /* скільки байтів уже у файлі */
static int write_ok = 1;

/* Ядро після кожного запису скидає кеш диска (щоб файли пережили раптове вимкнення). Для відео це
 * дорого: кадр — кілька сотень КБ, а скидання коштує мілісекунди й більше. Тож збираємо кадри
 * у пам'яті й віддаємо великими шматками. */
#define WBUF (2L << 20)
static unsigned char* wbuf; static long wlen;
static void fflush_big(void) { if (wlen > 0 && fwrite(wbuf, 1, (size_t)wlen, out) != (size_t)wlen) write_ok = 0; wlen = 0; }
static void fput(const void* p, long n) {
    if (n <= 0) return;
    fpos += n;
    if (!wbuf) wbuf = (unsigned char*)malloc((size_t)WBUF);
    if (wlen + n > WBUF) fflush_big();
    if (!wbuf || n > WBUF) { if (fwrite(p, 1, (size_t)n, out) != (size_t)n) write_ok = 0; return; }
    memcpy(wbuf + wlen, p, (size_t)n);
    wlen += n;
}
static void be32(unsigned char* p, unsigned v) { p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v; }

/* Атоми moov будуємо в пам'яті. */
static unsigned char* mb; static long ml, mcap;
static void mbyte(int b) {
    if (ml >= mcap) { mcap = mcap ? mcap * 2 : 65536; mb = (unsigned char*)realloc(mb, (size_t)mcap); }
    mb[ml++] = (unsigned char)b;
}
static void m16(unsigned v) { mbyte((int)(v >> 8)); mbyte((int)(v & 255)); }
static void m32(unsigned v) { m16(v >> 16); m16(v & 0xFFFF); }
static void m64(unsigned long long v) { m32((unsigned)(v >> 32)); m32((unsigned)v); }
static void mtag(const char* t) { for (int i = 0; i < 4; ++i) mbyte(t[i]); }
static long mopen(const char* tag) { const long at = ml; m32(0); mtag(tag); return at; }
static void mclose(long at) { be32(mb + at, (unsigned)(ml - at)); }
static void mzero(int n) { while (n-- > 0) mbyte(0); }
static void mmatrix(void) { m32(0x10000); m32(0); m32(0); m32(0); m32(0x10000); m32(0); m32(0); m32(0); m32(0x40000000); }
static void mpstr(const char* s, int field) {        /* рядок Pascal; field > 0 — поле фіксованої довжини */
    int n = (int)strlen(s);
    mbyte(n);
    for (int i = 0; i < n; ++i) mbyte(s[i]);
    if (field) mzero(field - 1 - n);
}

/* Відео */
static unsigned* vsize; static unsigned long long* voff; static unsigned* vdur; static long vcount, vcap;
/* Звук: шматки */
static unsigned long long* aoff; static unsigned* aframes; static long acount, acap; static unsigned long long atotal;

static void hdlr(const char* comp, const char* sub, const char* name) {
    long a = mopen("hdlr"); m32(0); mtag(comp); mtag(sub); m32(0); m32(0); m32(0); mpstr(name, 0); mclose(a);
}
static void dinf(void) {
    long a = mopen("dinf"); long b = mopen("dref"); m32(0); m32(1); long c = mopen("alis"); m32(1); mclose(c); mclose(b); mclose(a);
}

static void write_moov(int w, int h, int with_audio) {
    unsigned long long vdur_total = 0;
    for (long i = 0; i < vcount; ++i) vdur_total += vdur[i];
    const unsigned long long adur_ms = atotal * 1000 / 48000;
    const unsigned long long movie = vdur_total > adur_ms ? vdur_total : adur_ms;
    long moov = mopen("moov");
    long a = mopen("mvhd"); m32(0); m32(0); m32(0); m32(1000); m32((unsigned)movie); m32(0x10000); m16(0x100); mzero(10);
    mmatrix(); mzero(24); m32(with_audio ? 3 : 2); mclose(a);

    /* Відеодоріжка */
    long trak = mopen("trak");
    a = mopen("tkhd"); m32(0xF); m32(0); m32(0); m32(1); m32(0); m32((unsigned)vdur_total); mzero(8); m16(0); m16(0); m16(0); m16(0);
    mmatrix(); m32((unsigned)w << 16); m32((unsigned)h << 16); mclose(a);
    long mdia = mopen("mdia");
    a = mopen("mdhd"); m32(0); m32(0); m32(0); m32(1000); m32((unsigned)vdur_total); m16(0); m16(0); mclose(a);
    hdlr("mhlr", "vide", "VideoHandler");
    long minf = mopen("minf");
    a = mopen("vmhd"); m32(1); m16(0x40); m16(0x8000); m16(0x8000); m16(0x8000); mclose(a);
    hdlr("dhlr", "alis", "DataHandler");
    dinf();
    long stbl = mopen("stbl");
    a = mopen("stsd"); m32(0); m32(1);
    long e = mopen("jpeg"); mzero(6); m16(1); m16(0); m16(0); m32(0); m32(0); m32(512);
    m16((unsigned)w); m16((unsigned)h); m32(72u << 16); m32(72u << 16); m32(0); m16(1); mpstr("Photo - JPEG", 32); m16(24); m16(0xFFFF);
    mclose(e); mclose(a);
    a = mopen("stts"); m32(0);
    long cnt_at = ml; m32(0); long runs = 0;
    for (long i = 0; i < vcount;) { long j = i; while (j < vcount && vdur[j] == vdur[i]) ++j; m32((unsigned)(j - i)); m32(vdur[i]); ++runs; i = j; }
    be32(mb + cnt_at, (unsigned)runs); mclose(a);
    a = mopen("stss"); m32(0); m32((unsigned)vcount); for (long i = 0; i < vcount; ++i) m32((unsigned)(i + 1)); mclose(a);   /* усі кадри — ключові */
    a = mopen("stsc"); m32(0); m32(1); m32(1); m32(1); m32(1); mclose(a);
    a = mopen("stsz"); m32(0); m32(0); m32((unsigned)vcount); for (long i = 0; i < vcount; ++i) m32(vsize[i]); mclose(a);
    a = mopen("co64"); m32(0); m32((unsigned)vcount); for (long i = 0; i < vcount; ++i) m64(voff[i]); mclose(a);
    mclose(stbl); mclose(minf); mclose(mdia); mclose(trak);

    if (with_audio) {
        trak = mopen("trak");
        a = mopen("tkhd"); m32(0xF); m32(0); m32(0); m32(2); m32(0); m32((unsigned)adur_ms); mzero(8); m16(0); m16(1); m16(0x100); m16(0);
        mmatrix(); m32(0); m32(0); mclose(a);
        mdia = mopen("mdia");
        a = mopen("mdhd"); m32(0); m32(0); m32(0); m32(48000); m32((unsigned)atotal); m16(0); m16(0); mclose(a);
        hdlr("mhlr", "soun", "SoundHandler");
        minf = mopen("minf");
        a = mopen("smhd"); m32(0); m16(0); m16(0); mclose(a);
        hdlr("dhlr", "alis", "DataHandler");
        dinf();
        stbl = mopen("stbl");
        a = mopen("stsd"); m32(0); m32(1);
        e = mopen("sowt"); mzero(6); m16(1); m16(0); m16(0); m32(0); m16(2); m16(16); m16(0); m16(0); m32(48000u << 16);
        mclose(e); mclose(a);
        a = mopen("stts"); m32(0); m32(1); m32((unsigned)atotal); m32(1); mclose(a);
        a = mopen("stsc"); m32(0);
        cnt_at = ml; m32(0); runs = 0;
        for (long i = 0; i < acount;) { long j = i; while (j < acount && aframes[j] == aframes[i]) ++j; m32((unsigned)(i + 1)); m32(aframes[i]); m32(1); ++runs; i = j; }
        be32(mb + cnt_at, (unsigned)runs); mclose(a);
        a = mopen("stsz"); m32(0); m32(4); m32((unsigned)atotal); mclose(a);
        a = mopen("co64"); m32(0); m32((unsigned)acount); for (long i = 0; i < acount; ++i) m64(aoff[i]); mclose(a);
        mclose(stbl); mclose(minf); mclose(mdia); mclose(trak);
    }
    mclose(moov);
    fput(mb, ml);
}

static int add_video(long size, unsigned dur) {
    if (vcount == vcap) {
        vcap = vcap ? vcap * 2 : 1024;
        vsize = (unsigned*)realloc(vsize, (size_t)vcap * sizeof(unsigned));
        voff = (unsigned long long*)realloc(voff, (size_t)vcap * sizeof(unsigned long long));
        vdur = (unsigned*)realloc(vdur, (size_t)vcap * sizeof(unsigned));
        if (!vsize || !voff || !vdur) return 0;
    }
    vsize[vcount] = (unsigned)size; voff[vcount] = (unsigned long long)fpos; vdur[vcount] = dur;
    ++vcount;
    return 1;
}

/* ---------------------------------------------------------------- Звук ---- */
static short* apcm; static long apcm_len, apcm_cap;       /* у байтах: накопичене до запису шматка */
static int mic_on;

static void pump_audio(void) {
#ifndef HOST_TEST
    if (!mic_on) return;
    static long last_ms = -1000;                          /* виклик ядра недешевий: не частіше, ніж раз на 40 мс */
    const long t = uptime_ms();
    if (t - last_ms < 40) return;
    last_ms = t;
    for (int guard = 0; guard < 64; ++guard) {
        if (apcm_len + 19200 > apcm_cap) {
            apcm_cap = apcm_cap ? apcm_cap * 2 : 1 << 20;
            apcm = (short*)realloc(apcm, (size_t)apcm_cap);
            if (!apcm) { mic_on = 0; return; }
        }
        long n = audio_read_nowait((char*)apcm + apcm_len, 19200);
        if (n <= 0) { if (n < 0) mic_on = 0; return; }
        apcm_len += n & ~3L;
    }
#endif
}

static void flush_audio(void) {
    if (apcm_len < 4) return;
    if (acount == acap) {
        acap = acap ? acap * 2 : 1024;
        aoff = (unsigned long long*)realloc(aoff, (size_t)acap * sizeof(unsigned long long));
        aframes = (unsigned*)realloc(aframes, (size_t)acap * sizeof(unsigned));
        if (!aoff || !aframes) { mic_on = 0; return; }
    }
    aoff[acount] = (unsigned long long)fpos;
    aframes[acount] = (unsigned)(apcm_len / 4);
    ++acount;
    atotal += (unsigned long long)(apcm_len / 4);
    fput(apcm, apcm_len);
    apcm_len = 0;
}

/* ---------------------------------------------------------------- Головне ---- */
static void halve(const uint32_t* src, int sw, uint32_t* dst, int dw, int dh) {
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) {
            const uint32_t* a = src + (long)(2 * y) * sw + 2 * x;
            const uint32_t* b = a + sw;
            const uint32_t r = (((a[0] >> 16) & 255) + ((a[1] >> 16) & 255) + ((b[0] >> 16) & 255) + ((b[1] >> 16) & 255)) / 4;
            const uint32_t g = (((a[0] >> 8) & 255) + ((a[1] >> 8) & 255) + ((b[0] >> 8) & 255) + ((b[1] >> 8) & 255)) / 4;
            const uint32_t bl = ((a[0] & 255) + (a[1] & 255) + (b[0] & 255) + (b[1] & 255)) / 4;
            dst[(long)y * dw + x] = (r << 16) | (g << 8) | bl;
        }
}

/* Зменшення до 3/4: кожен піксель — середнє 2x2 у відповідному місці джерела. */
static void three_quarters(const uint32_t* src, int sw, int sh, uint32_t* dst, int dw, int dh) {
    for (int y = 0; y < dh; ++y) {
        int sy = y * 4 / 3;
        if (sy >= sh - 1) sy = sh - 2;
        for (int x = 0; x < dw; ++x) {
            int sx = x * 4 / 3;
            if (sx >= sw - 1) sx = sw - 2;
            const uint32_t* a = src + (long)sy * sw + sx;
            const uint32_t* b = a + sw;
            const uint32_t r = (((a[0] >> 16) & 255) + ((a[1] >> 16) & 255) + ((b[0] >> 16) & 255) + ((b[1] >> 16) & 255)) / 4;
            const uint32_t g = (((a[0] >> 8) & 255) + ((a[1] >> 8) & 255) + ((b[0] >> 8) & 255) + ((b[1] >> 8) & 255)) / 4;
            const uint32_t bl = ((a[0] & 255) + (a[1] & 255) + (b[0] & 255) + (b[1] & 255)) / 4;
            dst[(long)y * dw + x] = (r << 16) | (g << 8) | bl;
        }
    }
}

static int begin_file(const char* path) {
    out = fopen(path, "wb");
    if (!out) return 0;
    static const unsigned char ftyp[20] = {0, 0, 0, 20, 'f', 't', 'y', 'p', 'q', 't', ' ', ' ', 0, 0, 2, 0, 'q', 't', ' ', ' '};
    fput(ftyp, 20);
    static const unsigned char mdat[16] = {0, 0, 0, 1, 'm', 'd', 'a', 't', 0, 0, 0, 0, 0, 0, 0, 0};   /* розмір — у кінці */
    fput(mdat, 16);
    return 1;
}

static int end_file(int w, int h) {
    const long long mdat_size = fpos - 20;
    write_moov(w, h, acount > 0);
    unsigned char sz[8];
    be32(sz, (unsigned)(mdat_size >> 32)); be32(sz + 4, (unsigned)mdat_size);
    fflush_big();
    fflush(out);
    fseek(out, 28, SEEK_SET);
    if (fwrite(sz, 1, 8, out) != 8) write_ok = 0;
    fclose(out);
    return write_ok;
}

#ifdef HOST_TEST
/* Перевірка на комп'ютері розробника: синтетичні кадри -> test.mov і test.jpg. */
int main(void) {
    const int w = 320, h = 192;
    jpeg_init(75);
    jcap = w * h * 4 + 4096; jbuf = (unsigned char*)malloc((size_t)jcap);
    cache_init(w, h);
    uint32_t* fr = (uint32_t*)malloc((size_t)w * h * 4);
    uint32_t* pv = (uint32_t*)malloc((size_t)w * h * 4);
    begin_file("test.mov");
    for (int f = 0; f < 30; ++f) {
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x)
            fr[y * w + x] = ((uint32_t)((x + f * 4) & 255) << 16) | ((uint32_t)(y & 255) << 8) | (uint32_t)(((x / 16 + y / 16) & 1) ? 230 : 40);
        const long n = jpeg_encode(fr, pv, w, h, 0);
        memcpy(pv, fr, (size_t)w * h * 4);
        if (f == 0) { FILE* j = fopen("test.jpg", "wb"); fwrite(jbuf, 1, (size_t)n, j); fclose(j); }
        add_video(n, 100);
        fput(jbuf, n);
        apcm_cap = 4800 * 4; apcm = (short*)realloc(apcm, (size_t)apcm_cap);
        for (int i = 0; i < 4800; ++i) { short v = (short)(((i / 50) & 1) ? 3000 : -3000); apcm[2 * i] = v; apcm[2 * i + 1] = v; }
        apcm_len = 4800 * 4;
        flush_audio();
    }
    printf("ok=%d\n", end_file(w, h));
    return 0;
}
#else
static int num(const char* s) { int v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0'); return v; }

int main(int argc, char** argv) {
    if (argc < 10) { printf("usage: screenrec X Y W H FPS MIC POINTER SIZE(0|1|2) FILE.mov\n"); return 1; }
    const int x = num(argv[1]), y = num(argv[2]), w = num(argv[3]), h = num(argv[4]);
    int fps = num(argv[5]);
    mic_on = num(argv[6]);
    const int pointer = num(argv[7]), size = num(argv[8]);    /* 0 — повний, 1 — 3/4, 2 — половина */
    const char* path = argv[9];
    if (fps < 1 || fps > 60) fps = 30;
    if (w < 16 || h < 16) { rec_done(0, "Recording: the area is too small."); return 1; }
    const int ow = size == 2 ? (w / 2) & ~15 : size == 1 ? (w * 3 / 4) & ~15 : w;
    const int oh = size == 2 ? (h / 2) & ~15 : size == 1 ? (h * 3 / 4) & ~15 : h;
    uint32_t* frame = (uint32_t*)malloc((size_t)w * h * 4);
    uint32_t* last = (uint32_t*)malloc((size_t)w * h * 4);      /* минулий знятий кадр: однаковий — не кодуємо */
    uint32_t* small = size ? (uint32_t*)malloc((size_t)ow * oh * 4) : 0;
    uint32_t* small_last = size ? (uint32_t*)malloc((size_t)ow * oh * 4) : 0;
    jcap = (long)ow * oh * 3 + 65536;
    jbuf = (unsigned char*)malloc((size_t)jcap);
    if (!frame || !last || !jbuf || (size && (!small || !small_last)) || !cache_init(ow, oh)) { rec_done(0, "Recording: not enough memory."); return 1; }
    int have_last = 0;
    jpeg_init(70);
    if (!begin_file(path)) { rec_done(0, "Recording: cannot create the file in Videos."); return 1; }
    if (mic_on) { pump_audio(); apcm_len = 0; }     /* перший виклик вмикає мікрофон; старе — геть */
    const long interval = 1000 / fps;
    long t_prev = -1, next = uptime_ms();
    long work_ms = 0, work_n = 0;              /* скільки часу йде на кадр — для підсумку */
    for (;;) {
        pump_audio();
        const long now = uptime_ms();
        const int g = screen_grab(frame, x, y, w, h, pointer);
        if (g != 0) break;                     /* 1 — користувач зупинив; <0 — запис скасовано */
        /* Нічого не змінилось — кадр не пишемо: попередній просто триває довше. */
        if (!have_last || memcmp(frame, last, (size_t)w * h * 4)) {
            if (t_prev >= 0) vdur[vcount - 1] = (unsigned)(now - t_prev > 0 ? now - t_prev : 1);
            t_prev = now;
            if (size == 2) halve(frame, w, small, ow, oh);
            else if (size == 1) three_quarters(frame, w, h, small, ow, oh);
            const long n = jpeg_encode(size ? small : frame, size ? small_last : last, ow, oh, pump_audio);
            if (n > jcap) { write_ok = 0; break; }
            flush_audio();
            if (!add_video(n, (unsigned)interval)) { write_ok = 0; break; }
            fput(jbuf, n);
            if (!write_ok) break;
            uint32_t* t = frame; frame = last; last = t;            /* цей кадр стає минулим — без копіювання */
            t = small; small = small_last; small_last = t;
            have_last = 1;
            work_ms += uptime_ms() - now; ++work_n;
        }
        next += interval;
        const long ahead = next - uptime_ms();
        if (ahead < -3 * interval) next = uptime_ms();              /* сильно відстали — не наздоганяти */
        else if (ahead > 0) {
            if (!mic_on) sleep_ms((unsigned)ahead);
            else for (long left = ahead; left > 0; left -= 40) { pump_audio(); sleep_ms((unsigned)(left < 40 ? left : 40)); }
        }
    }
    if (vcount && t_prev >= 0) {               /* останній кадр — до моменту зупинки */
        const long d = uptime_ms() - t_prev;
        vdur[vcount - 1] = (unsigned)(d > 0 && d < 5000 ? d : interval);
    }
    pump_audio();
    flush_audio();
    if (mic_on) audio_read(0, 0);
    const int ok = vcount > 0 && end_file(ow, oh);
    if (ok) {
        char note[32];                         /* у сповіщення: скільки часу йшло на кадр */
        snprintf(note, sizeof note, "%ld ms/frame", work_n ? (work_ms + work_n / 2) / work_n : 0);
        rec_done(1, note);
    }
    else rec_done(0, write_ok ? "Recording: nothing was recorded." : "Recording: could not write the file (disk full?).");
    return ok ? 0 : 1;
}
#endif
