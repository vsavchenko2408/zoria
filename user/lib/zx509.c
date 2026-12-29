/* zx509 — сертифікати X.509: розбір DER, RSA, ECDSA (P-256, P-384), ланцюжок довіри.
 * Тут лише ПЕРЕВІРКА підписів відкритими ключами, тому час виконання не мусить бути сталим. */
#include "../include/zx509.h"
#include "../include/zcrypto.h"

typedef unsigned char u8;

static void xcopy(void* d, const void* s, size_t n) { u8* a = d; const u8* b = s; while (n--) *a++ = *b++; }
static void xzero(void* d, size_t n) { u8* a = d; while (n--) *a++ = 0; }
static int  xeq(const void* a, const void* b, size_t n) { const u8* x = a; const u8* y = b; while (n--) if (*x++ != *y++) return 0; return 1; }

/* ======================= великі числа (32-бітні "цифри", молодша перша) ======================= */
#define BN 132                       /* до 4224 біт: RSA-4096 з запасом */

typedef struct {
    int n;                           /* скільки цифр */
    uint32_t m[BN];                  /* модуль (непарний) */
    uint32_t minv;                   /* -m^-1 mod 2^32 */
    uint32_t r2[BN];                 /* R^2 mod m, R = 2^(32n) */
} mont;

static int bn_cmp(const uint32_t* a, const uint32_t* b, int n) {
    for (int i = n - 1; i >= 0; --i) { if (a[i] > b[i]) return 1; if (a[i] < b[i]) return -1; }
    return 0;
}
static uint32_t bn_sub(uint32_t* r, const uint32_t* a, const uint32_t* b, int n) {   /* повертає позику */
    uint64_t borrow = 0;
    for (int i = 0; i < n; ++i) {
        uint64_t d = (uint64_t)a[i] - b[i] - borrow;
        r[i] = (uint32_t)d;
        borrow = (d >> 63) & 1;
    }
    return (uint32_t)borrow;
}
static uint32_t bn_add(uint32_t* r, const uint32_t* a, const uint32_t* b, int n) {   /* повертає перенос */
    uint64_t c = 0;
    for (int i = 0; i < n; ++i) { c += (uint64_t)a[i] + b[i]; r[i] = (uint32_t)c; c >>= 32; }
    return (uint32_t)c;
}
static int bn_is_zero(const uint32_t* a, int n) { for (int i = 0; i < n; ++i) if (a[i]) return 0; return 1; }

/* Байти (старший перший) -> n цифр. 0 — число не влазить. */
static int bn_from_bytes(uint32_t* r, int n, const u8* b, int len) {
    while (len > 0 && *b == 0) { ++b; --len; }
    if (len > n * 4) return 0;
    xzero(r, (size_t)n * 4);
    for (int i = 0; i < len; ++i) {
        int k = len - 1 - i;                 /* номер байта від молодшого */
        r[k / 4] |= (uint32_t)b[i] << (8 * (k % 4));
    }
    return 1;
}
static void bn_to_bytes(u8* out, int len, const uint32_t* a, int n) {
    for (int i = 0; i < len; ++i) {
        int k = len - 1 - i;
        out[i] = k / 4 < n ? (u8)(a[k / 4] >> (8 * (k % 4))) : 0;
    }
}

static void mont_mul(const mont* M, uint32_t* r, const uint32_t* a, const uint32_t* b) {
    const int n = M->n;
    uint32_t t[BN + 2];
    xzero(t, sizeof(uint32_t) * (size_t)(n + 2));
    for (int i = 0; i < n; ++i) {
        uint64_t c = 0;
        const uint64_t bi = b[i];
        for (int j = 0; j < n; ++j) { c += (uint64_t)t[j] + (uint64_t)a[j] * bi; t[j] = (uint32_t)c; c >>= 32; }
        c += t[n]; t[n] = (uint32_t)c; t[n + 1] = (uint32_t)(c >> 32);
        const uint64_t mm = (uint32_t)(t[0] * M->minv);
        c = ((uint64_t)t[0] + mm * M->m[0]) >> 32;
        for (int j = 1; j < n; ++j) { c += (uint64_t)t[j] + mm * M->m[j]; t[j - 1] = (uint32_t)c; c >>= 32; }
        c += t[n]; t[n - 1] = (uint32_t)c; c >>= 32;
        t[n] = t[n + 1] + (uint32_t)c;
    }
    if (t[n] || bn_cmp(t, M->m, n) >= 0) bn_sub(t, t, M->m, n);
    xcopy(r, t, (size_t)n * 4);
}

/* Підготувати модуль m (байти, старший перший). 0 — не підходить. */
static int mont_init(mont* M, const u8* mb, int mlen) {
    while (mlen > 0 && *mb == 0) { ++mb; --mlen; }
    if (mlen <= 0) return 0;
    int n = (mlen + 3) / 4;
    if (n > BN) return 0;
    M->n = n;
    bn_from_bytes(M->m, n, mb, mlen);
    if (!(M->m[0] & 1)) return 0;
    uint32_t x = M->m[0];                       /* обернене за Ньютоном: x*m = 1 mod 2^32 */
    for (int i = 0; i < 5; ++i) x *= 2 - M->m[0] * x;
    M->minv = (uint32_t)(0u - x);
    /* R^2 mod m: подвоюємо 1 стільки разів, скільки біт у R^2. */
    uint32_t v[BN];
    xzero(v, sizeof v); v[0] = 1;
    if (n == 1 && M->m[0] == 1) return 0;
    for (int i = 0; i < 64 * n; ++i) {
        uint32_t carry = v[n - 1] >> 31;
        for (int k = n - 1; k > 0; --k) v[k] = (v[k] << 1) | (v[k - 1] >> 31);
        v[0] <<= 1;
        if (carry || bn_cmp(v, M->m, n) >= 0) bn_sub(v, v, M->m, n);
    }
    xcopy(M->r2, v, (size_t)n * 4);
    return 1;
}

static void mont_to(const mont* M, uint32_t* r, const uint32_t* a) { mont_mul(M, r, a, M->r2); }
static void mont_from(const mont* M, uint32_t* r, const uint32_t* a) {
    uint32_t one[BN]; xzero(one, sizeof one); one[0] = 1;
    mont_mul(M, r, a, one);
}

/* r = a^e mod m; a — звичайне число (< m), e — байти. Результат — звичайне число. */
static void mont_pow(const mont* M, uint32_t* r, const uint32_t* a, const u8* e, int elen) {
    uint32_t am[BN], x[BN], one[BN];
    xzero(one, sizeof one); one[0] = 1;
    mont_to(M, am, a);
    mont_to(M, x, one);
    for (int i = 0; i < elen; ++i)
        for (int b = 7; b >= 0; --b) {
            mont_mul(M, x, x, x);
            if ((e[i] >> b) & 1) mont_mul(M, x, x, am);
        }
    mont_from(M, r, x);
}

/* ======================= геш за номером ======================= */
enum { H_SHA256 = 1, H_SHA384 = 2, H_SHA512 = 3 };
static int hash_len(int h) { return h == H_SHA256 ? 32 : h == H_SHA384 ? 48 : h == H_SHA512 ? 64 : 0; }
static void hash_do(int h, const void* d, size_t n, u8* out) {
    if (h == H_SHA256) sha256(d, n, out);
    else if (h == H_SHA384) sha384(d, n, out);
    else sha512(d, n, out);
}

/* ======================= RSA ======================= */
static mont g_m;                      /* великий — не на стеку */

/* s^e mod n, результат у em (k байт). 0 — помилка. */
static int rsa_public(const u8* nb, int nlen, const u8* eb, int elen, const u8* sig, int slen, u8* em, int* k) {
    if (!mont_init(&g_m, nb, nlen)) return 0;
    while (nlen > 0 && *nb == 0) { ++nb; --nlen; }
    *k = nlen;
    if (slen > nlen || nlen < 128) return 0;                 /* ключі коротші за 1024 біт — ні */
    uint32_t s[BN], r[BN];
    if (!bn_from_bytes(s, g_m.n, sig, slen)) return 0;
    if (bn_cmp(s, g_m.m, g_m.n) >= 0) return 0;
    mont_pow(&g_m, r, s, eb, elen);
    bn_to_bytes(em, nlen, r, g_m.n);
    return 1;
}

static const char* rsa_pkcs1_verify(const u8* nb, int nlen, const u8* eb, int elen, int h,
                                    const u8* digest, const u8* sig, int slen) {
    static u8 em[BN * 4];
    int k;
    if (!rsa_public(nb, nlen, eb, elen, sig, slen, em, &k)) return "bad RSA key or signature";
    static const u8 p256[] = {0x30,0x31,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x01,0x05,0x00,0x04,0x20};
    static const u8 p384[] = {0x30,0x41,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x02,0x05,0x00,0x04,0x30};
    static const u8 p512[] = {0x30,0x51,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x03,0x05,0x00,0x04,0x40};
    const u8* pre = h == H_SHA256 ? p256 : h == H_SHA384 ? p384 : p512;
    const int hl = hash_len(h), tlen = 19 + hl;
    if (k < tlen + 11) return "RSA key too short";
    if (em[0] != 0 || em[1] != 1) return "RSA signature does not match";
    int ps = k - tlen - 3;
    for (int i = 0; i < ps; ++i) if (em[2 + i] != 0xFF) return "RSA signature does not match";
    if (em[2 + ps] != 0) return "RSA signature does not match";
    if (!xeq(em + 3 + ps, pre, 19) || !xeq(em + 3 + ps + 19, digest, (size_t)hl)) return "RSA signature does not match";
    return 0;
}

/* RSASSA-PSS з MGF1 тим самим гешем; довжина солі — будь-яка (визначається з даних). */
static const char* rsa_pss_verify(const u8* nb, int nlen, const u8* eb, int elen, int h,
                                  const u8* digest, const u8* sig, int slen) {
    static u8 em[BN * 4];
    int k;
    if (!rsa_public(nb, nlen, eb, elen, sig, slen, em, &k)) return "bad RSA key or signature";
    /* modBits: скільки біт у модулі */
    int top = 0; { u8 b0 = 0; const u8* p = nb; int l = nlen; while (l > 0 && *p == 0) { ++p; --l; } b0 = *p; while (b0) { ++top; b0 >>= 1; } }
    const int modbits = (k - 1) * 8 + top, embits = modbits - 1, emlen = (embits + 7) / 8;
    const u8* EM = em + (k - emlen);                 /* якщо emLen = k-1, перший байт має бути 0 */
    if (emlen < k && em[0] != 0) return "RSA-PSS signature does not match";
    const int hl = hash_len(h);
    if (emlen < hl + 2 || EM[emlen - 1] != 0xbc) return "RSA-PSS signature does not match";
    const int dblen = emlen - hl - 1;
    const u8* H = EM + dblen;
    static u8 db[BN * 4];
    /* MGF1 */
    for (int done = 0, ctr = 0; done < dblen; ++ctr) {
        u8 seed[64 + 4], out[64];
        xcopy(seed, H, (size_t)hl);
        seed[hl] = (u8)(ctr >> 24); seed[hl + 1] = (u8)(ctr >> 16); seed[hl + 2] = (u8)(ctr >> 8); seed[hl + 3] = (u8)ctr;
        hash_do(h, seed, (size_t)hl + 4, out);
        for (int i = 0; i < hl && done < dblen; ++i, ++done) db[done] = EM[done] ^ out[i];
    }
    const int zbits = 8 * emlen - embits;
    if (EM[0] >> (8 - zbits) && zbits) return "RSA-PSS signature does not match";
    db[0] &= (u8)(0xFF >> zbits);
    int i = 0;
    while (i < dblen && db[i] == 0) ++i;
    if (i >= dblen || db[i] != 1) return "RSA-PSS signature does not match";
    const u8* salt = db + i + 1;
    const int saltlen = dblen - i - 1;
    static u8 mp[8 + 64 + BN * 4];
    xzero(mp, 8);
    xcopy(mp + 8, digest, (size_t)hl);
    xcopy(mp + 8 + hl, salt, (size_t)saltlen);
    u8 h2[64];
    hash_do(h, mp, (size_t)(8 + hl + saltlen), h2);
    if (!xeq(h2, H, (size_t)hl)) return "RSA-PSS signature does not match";
    return 0;
}

/* ======================= еліптичні криві P-256 і P-384 ======================= */
#define EN 12                          /* найбільше: P-384 = 12 цифр */

typedef struct {
    int bytes;                         /* 32 або 48 */
    mont p, n;
    uint32_t b[EN], gx[EN], gy[EN], one[EN];   /* у формі Монтгомері за p */
    int ready;
} curve;

typedef struct { uint32_t x[EN], y[EN], z[EN]; } pt;   /* якобіанові координати; z = 0 — нескінченність */

static curve g_p256, g_p384;

static int hexval(char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; }
static int from_hex(u8* out, const char* h) { int n = 0; while (h[0] && h[1]) { out[n++] = (u8)(hexval(h[0]) * 16 + hexval(h[1])); h += 2; } return n; }

static void curve_setup(curve* c, int bytes, const char* p, const char* n, const char* b, const char* gx, const char* gy) {
    u8 t[48]; int l;
    c->bytes = bytes;
    l = from_hex(t, p); mont_init(&c->p, t, l);
    l = from_hex(t, n); mont_init(&c->n, t, l);
    uint32_t v[BN], one[BN];
    l = from_hex(t, b);  bn_from_bytes(v, c->p.n, t, l); mont_to(&c->p, c->b, v);
    l = from_hex(t, gx); bn_from_bytes(v, c->p.n, t, l); mont_to(&c->p, c->gx, v);
    l = from_hex(t, gy); bn_from_bytes(v, c->p.n, t, l); mont_to(&c->p, c->gy, v);
    xzero(one, sizeof one); one[0] = 1;
    mont_to(&c->p, c->one, one);
    c->ready = 1;
}

static curve* get_curve(int bytes) {
    if (bytes == 32) {
        if (!g_p256.ready) curve_setup(&g_p256, 32,
            "ffffffff00000001000000000000000000000000ffffffffffffffffffffffff",
            "ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551",
            "5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b",
            "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296",
            "4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5");
        return &g_p256;
    }
    if (bytes == 48) {
        if (!g_p384.ready) curve_setup(&g_p384, 48,
            "fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffeffffffff0000000000000000ffffffff",
            "ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf581a0db248b0a77aecec196accc52973",
            "b3312fa7e23ee7e4988e056be3f82d19181d9c6efe8141120314088f5013875ac656398d8a2ed19d2a85c8edd3ec2aef",
            "aa87ca22be8b05378eb1c71ef320ad746e1d3b628ba79b9859f741e082542a385502f25dbf55296c3a545e3872760ab7",
            "3617de4a96262c6f5d9e98bf9292dc29f8f41dbd289a147ce9da3113b5f0b8c00a60b1ce1d7e819d7a431d7c90ea0e5f");
        return &g_p384;
    }
    return 0;
}

static void fadd(const curve* c, uint32_t* r, const uint32_t* a, const uint32_t* b) {
    const int n = c->p.n;
    uint32_t carry = bn_add(r, a, b, n);
    if (carry || bn_cmp(r, c->p.m, n) >= 0) bn_sub(r, r, c->p.m, n);
}
static void fsub(const curve* c, uint32_t* r, const uint32_t* a, const uint32_t* b) {
    const int n = c->p.n;
    if (bn_sub(r, a, b, n)) bn_add(r, r, c->p.m, n);
}
static void fmul(const curve* c, uint32_t* r, const uint32_t* a, const uint32_t* b) { mont_mul(&c->p, r, a, b); }

static void pt_double(const curve* c, pt* r, const pt* a) {
    const int n = c->p.n;
    if (bn_is_zero(a->z, n) || bn_is_zero(a->y, n)) { xzero(r, sizeof *r); return; }
    uint32_t delta[EN], gamma[EN], beta[EN], alpha[EN], t1[EN], t2[EN], x3[EN], y3[EN], z3[EN];
    fmul(c, delta, a->z, a->z);
    fmul(c, gamma, a->y, a->y);
    fmul(c, beta, a->x, gamma);
    fsub(c, t1, a->x, delta);
    fadd(c, t2, a->x, delta);
    fmul(c, alpha, t1, t2);
    fadd(c, t1, alpha, alpha); fadd(c, alpha, t1, alpha);          /* alpha = 3(x-d)(x+d) */
    fmul(c, x3, alpha, alpha);
    fadd(c, t1, beta, beta); fadd(c, t1, t1, t1); fadd(c, t2, t1, t1);   /* t1 = 4b, t2 = 8b */
    fsub(c, x3, x3, t2);
    fadd(c, z3, a->y, a->z);
    fmul(c, z3, z3, z3);
    fsub(c, z3, z3, gamma);
    fsub(c, z3, z3, delta);
    fsub(c, t1, t1, x3);
    fmul(c, y3, alpha, t1);
    fmul(c, t2, gamma, gamma);
    fadd(c, t2, t2, t2); fadd(c, t2, t2, t2); fadd(c, t2, t2, t2);   /* 8 gamma^2 */
    fsub(c, y3, y3, t2);
    xcopy(r->x, x3, sizeof x3); xcopy(r->y, y3, sizeof y3); xcopy(r->z, z3, sizeof z3);
}

static void pt_add(const curve* c, pt* r, const pt* a, const pt* b) {
    const int n = c->p.n;
    if (bn_is_zero(a->z, n)) { *r = *b; return; }
    if (bn_is_zero(b->z, n)) { *r = *a; return; }
    uint32_t z1z1[EN], z2z2[EN], u1[EN], u2[EN], s1[EN], s2[EN], h[EN], i[EN], j[EN], rr[EN], v[EN], t[EN];
    fmul(c, z1z1, a->z, a->z);
    fmul(c, z2z2, b->z, b->z);
    fmul(c, u1, a->x, z2z2);
    fmul(c, u2, b->x, z1z1);
    fmul(c, t, b->z, z2z2); fmul(c, s1, a->y, t);
    fmul(c, t, a->z, z1z1); fmul(c, s2, b->y, t);
    fsub(c, h, u2, u1);
    fsub(c, rr, s2, s1);
    if (bn_is_zero(h, n)) {
        if (bn_is_zero(rr, n)) { pt_double(c, r, a); return; }
        xzero(r, sizeof *r); return;
    }
    fadd(c, rr, rr, rr);
    fadd(c, i, h, h); fmul(c, i, i, i);
    fmul(c, j, h, i);
    fmul(c, v, u1, i);
    pt o;
    fmul(c, o.x, rr, rr); fsub(c, o.x, o.x, j); fsub(c, o.x, o.x, v); fsub(c, o.x, o.x, v);
    fsub(c, t, v, o.x); fmul(c, o.y, rr, t);
    fmul(c, t, s1, j); fadd(c, t, t, t); fsub(c, o.y, o.y, t);
    fadd(c, t, a->z, b->z); fmul(c, t, t, t); fsub(c, t, t, z1z1); fsub(c, t, t, z2z2); fmul(c, o.z, t, h);
    *r = o;
}

/* Перевірка ECDSA: hash (будь-якої довжини), підпис DER або сирий r||s, ключ 04||X||Y. */
static const char* ecdsa_verify(int bytes, const u8* point, int plen, const u8* hash, int hlen,
                                const u8* rb, int rlen, const u8* sb, int slen) {
    curve* c = get_curve(bytes);
    if (!c) return "unsupported curve";
    const int n = c->p.n;
    if (plen != 1 + 2 * bytes || point[0] != 4) return "bad EC public key";
    uint32_t qx[BN], qy[BN], r[BN], s[BN], z[BN];
    if (!bn_from_bytes(qx, n, point + 1, bytes) || !bn_from_bytes(qy, n, point + 1 + bytes, bytes)) return "bad EC public key";
    if (bn_cmp(qx, c->p.m, n) >= 0 || bn_cmp(qy, c->p.m, n) >= 0) return "bad EC public key";
    if (!bn_from_bytes(r, n, rb, rlen) || !bn_from_bytes(s, n, sb, slen)) return "ECDSA signature does not match";
    if (bn_is_zero(r, n) || bn_is_zero(s, n) || bn_cmp(r, c->n.m, n) >= 0 || bn_cmp(s, c->n.m, n) >= 0)
        return "ECDSA signature does not match";
    /* z — ліві біти гешу */
    if (hlen > bytes) hlen = bytes;
    bn_from_bytes(z, n, hash, hlen);
    if (bn_cmp(z, c->n.m, n) >= 0) bn_sub(z, z, c->n.m, n);
    /* Точка ключа на кривій: y^2 = x^3 - 3x + b */
    pt Q, G, GQ, R;
    mont_to(&c->p, Q.x, qx); mont_to(&c->p, Q.y, qy); xcopy(Q.z, c->one, sizeof Q.z);
    {
        uint32_t l[EN], rt[EN], t[EN];
        fmul(c, l, Q.y, Q.y);
        fmul(c, t, Q.x, Q.x); fmul(c, rt, t, Q.x);
        fsub(c, rt, rt, Q.x); fsub(c, rt, rt, Q.x); fsub(c, rt, rt, Q.x);
        fadd(c, rt, rt, c->b);
        if (bn_cmp(l, rt, n) != 0) return "EC public key is not on the curve";
    }
    /* w = s^-1 mod n (мале Ферма), u1 = z*w, u2 = r*w */
    uint32_t w[BN], u1[BN], u2[BN], t[BN];
    {
        u8 e[48]; uint32_t nm2[BN], two[BN];
        xzero(two, sizeof two); two[0] = 2;
        bn_sub(nm2, c->n.m, two, n);
        bn_to_bytes(e, bytes, nm2, n);
        mont_pow(&c->n, w, s, e, bytes);
    }
    mont_to(&c->n, t, w);            /* t = wR; mont_mul(z, wR) = z*w */
    mont_mul(&c->n, u1, z, t);
    mont_mul(&c->n, u2, r, t);
    xcopy(G.x, c->gx, sizeof G.x); xcopy(G.y, c->gy, sizeof G.y); xcopy(G.z, c->one, sizeof G.z);
    pt_add(c, &GQ, &G, &Q);
    xzero(&R, sizeof R);
    u8 e1[48], e2[48];
    bn_to_bytes(e1, bytes, u1, n);
    bn_to_bytes(e2, bytes, u2, n);
    for (int i = 0; i < bytes; ++i)
        for (int b = 7; b >= 0; --b) {
            pt_double(c, &R, &R);
            int k = ((e1[i] >> b) & 1) | (((e2[i] >> b) & 1) << 1);
            if (k == 1) pt_add(c, &R, &R, &G);
            else if (k == 2) pt_add(c, &R, &R, &Q);
            else if (k == 3) pt_add(c, &R, &R, &GQ);
        }
    if (bn_is_zero(R.z, n)) return "ECDSA signature does not match";
    /* x = X / Z^2 */
    uint32_t zi[BN], zz[BN], x[BN], plain[BN];
    {
        u8 e[48]; uint32_t pm2[BN], two[BN], zplain[BN];
        xzero(two, sizeof two); two[0] = 2;
        bn_sub(pm2, c->p.m, two, n);
        bn_to_bytes(e, bytes, pm2, n);
        mont_from(&c->p, zplain, R.z);
        mont_pow(&c->p, zi, zplain, e, bytes);      /* звичайне число */
        mont_to(&c->p, zi, zi);
    }
    fmul(c, zz, zi, zi);
    fmul(c, x, R.x, zz);
    mont_from(&c->p, plain, x);
    if (bn_cmp(plain, c->n.m, n) >= 0) bn_sub(plain, plain, c->n.m, n);
    if (bn_cmp(plain, r, n) != 0) return "ECDSA signature does not match";
    return 0;
}

/* ======================= DER ======================= */
typedef struct { const u8* p; const u8* end; } der;

/* Наступний елемент: тег, значення, і весь елемент (з заголовком). 0 — кінець або помилка. */
static int der_next(der* d, int* tag, der* val, const u8** whole, int* wlen) {
    if (d->p >= d->end || d->end - d->p < 2) return 0;
    const u8* start = d->p;
    int t = *d->p++;
    if ((t & 0x1f) == 0x1f) return 0;                     /* довгі теги в сертифікатах не трапляються */
    long len = *d->p++;
    if (len & 0x80) {
        int k = (int)(len & 0x7f);
        if (k == 0 || k > 3 || d->end - d->p < k) return 0;
        len = 0;
        while (k--) len = (len << 8) | *d->p++;
    }
    if (len > d->end - d->p) return 0;
    if (tag) *tag = t;
    if (val) { val->p = d->p; val->end = d->p + len; }
    d->p += len;
    if (whole) *whole = start;
    if (wlen) *wlen = (int)(d->p - start);
    return 1;
}
static int der_expect(der* d, int tag, der* val) {
    int t;
    return der_next(d, &t, val, 0, 0) && t == tag;
}
static int oid_is(const der* v, const u8* oid, int n) { return v->end - v->p == n && xeq(v->p, oid, (size_t)n); }

static const u8 OID_RSA[] = {0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x01};
static const u8 OID_RSA_SHA256[] = {0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0b};
static const u8 OID_RSA_SHA384[] = {0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0c};
static const u8 OID_RSA_SHA512[] = {0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0d};
static const u8 OID_RSA_PSS[] = {0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x01,0x0a};
static const u8 OID_EC[] = {0x2a,0x86,0x48,0xce,0x3d,0x02,0x01};
static const u8 OID_P256[] = {0x2a,0x86,0x48,0xce,0x3d,0x03,0x01,0x07};
static const u8 OID_P384[] = {0x2b,0x81,0x04,0x00,0x22};
static const u8 OID_ECDSA_SHA256[] = {0x2a,0x86,0x48,0xce,0x3d,0x04,0x03,0x02};
static const u8 OID_ECDSA_SHA384[] = {0x2a,0x86,0x48,0xce,0x3d,0x04,0x03,0x03};
static const u8 OID_ECDSA_SHA512[] = {0x2a,0x86,0x48,0xce,0x3d,0x04,0x03,0x04};
static const u8 OID_SHA256[] = {0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x01};
static const u8 OID_SHA384[] = {0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x02};
static const u8 OID_SHA512[] = {0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x03};
static const u8 OID_SAN[] = {0x55,0x1d,0x11};
static const u8 OID_BASIC[] = {0x55,0x1d,0x13};
static const u8 OID_CN[] = {0x55,0x04,0x03};
static const u8 OID_ORG[] = {0x55,0x04,0x0a};

enum { K_NONE, K_RSA, K_EC256, K_EC384 };
enum { S_NONE, S_RSA, S_PSS, S_ECDSA };

typedef struct {
    int key_type;
    der rsa_n, rsa_e, ec_point;
} pubkey;

typedef struct {
    const u8* tbs; int tbs_len;
    int sig_kind, sig_hash;
    der sig;                         /* вміст BIT STRING без байта "невикористаних біт" */
    const u8* issuer; int issuer_len;
    const u8* subject; int subject_len;
    long not_before, not_after;
    pubkey key;
    int is_ca;                       /* -1 — розширення basicConstraints немає */
    der san; int has_san;
} cert;

static int parse_key(der spki, pubkey* k) {
    der alg, algv, bits;
    k->key_type = K_NONE;
    if (!der_expect(&spki, 0x30, &alg)) return 0;
    if (!der_expect(&alg, 0x06, &algv)) return 0;
    if (!der_expect(&spki, 0x03, &bits) || bits.end - bits.p < 2 || bits.p[0] != 0) return 0;
    bits.p++;
    if (oid_is(&algv, OID_RSA, sizeof OID_RSA)) {
        der seq;
        if (!der_expect(&bits, 0x30, &seq)) return 0;
        if (!der_expect(&seq, 0x02, &k->rsa_n) || !der_expect(&seq, 0x02, &k->rsa_e)) return 0;
        k->key_type = K_RSA;
        return 1;
    }
    if (oid_is(&algv, OID_EC, sizeof OID_EC)) {
        der cv;
        if (!der_expect(&alg, 0x06, &cv)) return 0;
        if (oid_is(&cv, OID_P256, sizeof OID_P256)) k->key_type = K_EC256;
        else if (oid_is(&cv, OID_P384, sizeof OID_P384)) k->key_type = K_EC384;
        else return 0;
        k->ec_point = bits;
        return 1;
    }
    return 0;
}

static long days_from_civil(long y, int m, int d) {
    y -= m <= 2;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const long yoe = y - era * 400;
    const long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}
static int dig2(const u8* p) { return (p[0] - '0') * 10 + (p[1] - '0'); }
static int parse_time(der* d, long* out) {
    int t; der v;
    if (!der_next(d, &t, &v, 0, 0)) return 0;
    const u8* p = v.p; long n = v.end - v.p, year;
    if (t == 0x17 && n >= 13) { year = dig2(p); year += year < 50 ? 2000 : 1900; p += 2; }
    else if (t == 0x18 && n >= 15) { year = dig2(p) * 100 + dig2(p + 2); p += 4; }
    else return 0;
    const int mo = dig2(p), dd = dig2(p + 2), hh = dig2(p + 4), mi = dig2(p + 6), ss = dig2(p + 8);
    *out = ((days_from_civil(year, mo, dd) * 24 + hh) * 60 + mi) * 60 + ss;
    return 1;
}

/* Алгоритм підпису сертифіката: SEQUENCE { OID, параметри } */
static int parse_sigalg(der alg, int* kind, int* hash) {
    der oid;
    if (!der_expect(&alg, 0x06, &oid)) return 0;
    *kind = S_NONE; *hash = 0;
    if (oid_is(&oid, OID_RSA_SHA256, 9)) { *kind = S_RSA; *hash = H_SHA256; }
    else if (oid_is(&oid, OID_RSA_SHA384, 9)) { *kind = S_RSA; *hash = H_SHA384; }
    else if (oid_is(&oid, OID_RSA_SHA512, 9)) { *kind = S_RSA; *hash = H_SHA512; }
    else if (oid_is(&oid, OID_ECDSA_SHA256, 8)) { *kind = S_ECDSA; *hash = H_SHA256; }
    else if (oid_is(&oid, OID_ECDSA_SHA384, 8)) { *kind = S_ECDSA; *hash = H_SHA384; }
    else if (oid_is(&oid, OID_ECDSA_SHA512, 8)) { *kind = S_ECDSA; *hash = H_SHA512; }
    else if (oid_is(&oid, OID_RSA_PSS, 9)) {
        /* параметри: [0] hashAlgorithm { OID, ... } */
        *kind = S_PSS; *hash = H_SHA256;
        der params, item, h, ho;
        int t;
        if (der_expect(&alg, 0x30, &params) && der_next(&params, &t, &item, 0, 0) && t == 0xA0
            && der_expect(&item, 0x30, &h) && der_expect(&h, 0x06, &ho)) {
            if (oid_is(&ho, OID_SHA384, 9)) *hash = H_SHA384;
            else if (oid_is(&ho, OID_SHA512, 9)) *hash = H_SHA512;
            else if (!oid_is(&ho, OID_SHA256, 9)) return 0;
        } else return 0;                                 /* PSS з SHA-1 за замовчуванням — ні */
    }
    else return 0;
    return 1;
}

static int parse_cert(const u8* data, int len, cert* c) {
    xzero(c, sizeof *c);
    c->is_ca = -1;
    der all = {data, data + len}, crt, tbs, alg, sigbits;
    if (!der_expect(&all, 0x30, &crt)) return 0;
    const u8* tbs_start; int tbs_len, t;
    if (!der_next(&crt, &t, &tbs, &tbs_start, &tbs_len) || t != 0x30) return 0;
    c->tbs = tbs_start; c->tbs_len = tbs_len;
    if (!der_expect(&crt, 0x30, &alg)) return 0;
    if (!parse_sigalg(alg, &c->sig_kind, &c->sig_hash)) c->sig_kind = S_NONE;
    if (!der_expect(&crt, 0x03, &sigbits) || sigbits.end - sigbits.p < 1 || sigbits.p[0] != 0) return 0;
    sigbits.p++;
    c->sig = sigbits;
    /* tbsCertificate */
    der item;
    const u8* w; int wl;
    if (!der_next(&tbs, &t, &item, 0, 0)) return 0;
    if (t == 0xA0 && !der_next(&tbs, &t, &item, 0, 0)) return 0;   /* версія, потім серійний номер */
    if (t != 0x02) return 0;
    if (!der_expect(&tbs, 0x30, &item)) return 0;                   /* алгоритм (повтор) */
    if (!der_next(&tbs, &t, &item, &w, &wl) || t != 0x30) return 0; /* видавець */
    c->issuer = w; c->issuer_len = wl;
    der validity;
    if (!der_expect(&tbs, 0x30, &validity)) return 0;
    if (!parse_time(&validity, &c->not_before) || !parse_time(&validity, &c->not_after)) return 0;
    if (!der_next(&tbs, &t, &item, &w, &wl) || t != 0x30) return 0; /* суб'єкт */
    c->subject = w; c->subject_len = wl;
    der spki;
    if (!der_expect(&tbs, 0x30, &spki)) return 0;
    parse_key(spki, &c->key);
    /* розширення: [3] { SEQUENCE { SEQUENCE { OID, [BOOLEAN], OCTET STRING } ... } } */
    while (der_next(&tbs, &t, &item, 0, 0)) {
        if (t != 0xA3) continue;
        der exts;
        if (!der_expect(&item, 0x30, &exts)) break;
        der ext;
        while (der_expect(&exts, 0x30, &ext)) {
            der oid, v;
            if (!der_expect(&ext, 0x06, &oid)) continue;
            if (!der_next(&ext, &t, &v, 0, 0)) continue;
            if (t == 0x01 && !der_next(&ext, &t, &v, 0, 0)) continue;   /* critical */
            if (t != 0x04) continue;
            if (oid_is(&oid, OID_SAN, 3)) {
                if (der_expect(&v, 0x30, &c->san)) c->has_san = 1;
            } else if (oid_is(&oid, OID_BASIC, 3)) {
                der bc, b;
                c->is_ca = 0;
                if (der_expect(&v, 0x30, &bc) && der_next(&bc, &t, &b, 0, 0) && t == 0x01 && b.end > b.p && b.p[0])
                    c->is_ca = 1;
            }
        }
    }
    return 1;
}

/* Перевірити підпис "msg" ключем k. */
static const char* verify_with(const pubkey* k, int kind, int h, const u8* msg, int mlen, const u8* sig, int slen) {
    u8 digest[64];
    if (!h) return "unsupported signature hash";
    hash_do(h, msg, (size_t)mlen, digest);
    if (kind == S_RSA || kind == S_PSS) {
        if (k->key_type != K_RSA) return "signature type does not match the key";
        const u8* n = k->rsa_n.p; int nl = (int)(k->rsa_n.end - n);
        const u8* e = k->rsa_e.p; int el = (int)(k->rsa_e.end - e);
        return kind == S_RSA ? rsa_pkcs1_verify(n, nl, e, el, h, digest, sig, slen)
                             : rsa_pss_verify(n, nl, e, el, h, digest, sig, slen);
    }
    if (kind == S_ECDSA) {
        if (k->key_type != K_EC256 && k->key_type != K_EC384) return "signature type does not match the key";
        der d = {sig, sig + slen}, seq, r, s;
        if (!der_expect(&d, 0x30, &seq) || !der_expect(&seq, 0x02, &r) || !der_expect(&seq, 0x02, &s))
            return "bad ECDSA signature";
        return ecdsa_verify(k->key_type == K_EC256 ? 32 : 48, k->ec_point.p, (int)(k->ec_point.end - k->ec_point.p),
                            digest, hash_len(h), r.p, (int)(r.end - r.p), s.p, (int)(s.end - s.p));
    }
    return "unsupported signature algorithm";
}

/* ======================= корені ======================= */
static const u8* g_roots = 0;
static long g_roots_len = 0;
static int g_roots_n = 0;

int zx509_roots_set(const unsigned char* data, long len) {
    if (len < 8 || !xeq(data, "ZROOTS1\n", 8)) return -1;
    long p = 8; int n = 0;
    while (p + 2 <= len) {
        for (int f = 0; f < 3; ++f) {
            if (p + 2 > len) return -1;
            long l = (data[p] << 8) | data[p + 1];
            p += 2 + l;
            if (p > len) return -1;
        }
        ++n;
    }
    g_roots = data; g_roots_len = len; g_roots_n = n;
    return n;
}
int zx509_roots_count(void) { return g_roots_n; }

/* Знайти корінь із суб'єктом name. idx — з якого шукати; повертає наступний індекс або -1. */
static long root_find(long from, const u8* name, int nlen, der* spki_out, const u8** label, int* label_len) {
    long p = from ? from : 8;
    while (g_roots && p + 2 <= g_roots_len) {
        int sl = (g_roots[p] << 8) | g_roots[p + 1];
        const u8* s = g_roots + p + 2;
        long q = p + 2 + sl;
        int kl = (g_roots[q] << 8) | g_roots[q + 1];
        const u8* k = g_roots + q + 2;
        long r = q + 2 + kl;
        int ll = (g_roots[r] << 8) | g_roots[r + 1];
        long next = r + 2 + ll;
        if (sl == nlen && xeq(s, name, (size_t)nlen)) {
            spki_out->p = k; spki_out->end = k + kl;
            if (label) { *label = g_roots + r + 2; *label_len = ll; }
            return next;
        }
        p = next;
    }
    return -1;
}

/* ======================= ім'я сайту ======================= */
static int lower_c(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int name_match(const u8* pat, int plen, const char* host) {
    int hl = (int)strlen(host);
    if (plen >= 2 && pat[0] == '*' && pat[1] == '.') {
        /* *.example.com — рівно одна мітка зліва */
        const char* dot = strchr(host, '.');
        if (!dot || dot == host) return 0;
        int rest = hl - (int)(dot - host);
        if (rest != plen - 1) return 0;
        for (int i = 0; i < rest; ++i) if (lower_c(dot[i]) != lower_c(pat[1 + i])) return 0;
        return 1;
    }
    if (plen != hl) return 0;
    for (int i = 0; i < hl; ++i) if (lower_c(pat[i]) != lower_c((u8)host[i])) return 0;
    return 1;
}
static int parse_ipv4(const char* s, u8 ip[4]) {
    for (int i = 0; i < 4; ++i) {
        int v = 0, d = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10 + (*s++ - '0'); ++d; }
        if (!d || v > 255) return 0;
        ip[i] = (u8)v;
        if (i < 3) { if (*s != '.') return 0; ++s; }
    }
    return *s == 0;
}
static int host_matches(const cert* c, const char* host) {
    if (!c->has_san) return 0;
    u8 ip[4];
    const int is_ip = parse_ipv4(host, ip);
    der san = c->san, v;
    int t;
    while (der_next(&san, &t, &v, 0, 0)) {
        if (t == 0x82 && !is_ip && name_match(v.p, (int)(v.end - v.p), host)) return 1;
        if (t == 0x87 && is_ip && v.end - v.p == 4 && xeq(v.p, ip, 4)) return 1;
    }
    return 0;
}

/* ======================= ланцюжок ======================= */
static char g_why[160];

const char* zx509_verify_chain(const unsigned char* const* certs, const int* lens, int n, const char* host, long now) {
    static cert cs[10];
    if (n <= 0) return "the server sent no certificate";
    if (n > 10) n = 10;
    for (int i = 0; i < n; ++i)
        if (!parse_cert(certs[i], lens[i], &cs[i])) return i ? "cannot read an intermediate certificate" : "cannot read the site certificate";
    if (!g_roots_n) return "no root certificates loaded (/initrd/etc/roots.bin)";
    const cert* leaf = &cs[0];
    const long slack = 24 * 3600;           /* годинник ноутбука може бути трохи неточним */
    if (now + slack < leaf->not_before) return "the certificate is not valid yet (check the clock)";
    if (now - slack > leaf->not_after) return "the certificate has expired (or the clock is wrong)";
    if (!host_matches(leaf, host)) {
        snprintf(g_why, sizeof g_why, "the certificate is not for %s", host);
        return g_why;
    }
    int used[10] = {0};
    const cert* cur = leaf;
    for (int depth = 0; depth < 8; ++depth) {
        /* 1) Видавець — корінь зі сховища? */
        long from = 0;
        der spki;
        while ((from = root_find(from, cur->issuer, cur->issuer_len, &spki, 0, 0)) > 0) {
            pubkey rk;
            der inner;
            if (!der_expect(&spki, 0x30, &inner) || !parse_key(inner, &rk)) continue;
            if (!verify_with(&rk, cur->sig_kind, cur->sig_hash, cur->tbs, cur->tbs_len, cur->sig.p, (int)(cur->sig.end - cur->sig.p)))
                return 0;                                          /* дійшли до довіреного кореня */
        }
        /* 2) Видавець — серед надісланих сервером? */
        int found = -1;
        for (int i = 1; i < n; ++i) {
            if (used[i]) continue;
            if (cs[i].subject_len != cur->issuer_len || !xeq(cs[i].subject, cur->issuer, (size_t)cur->issuer_len)) continue;
            if (verify_with(&cs[i].key, cur->sig_kind, cur->sig_hash, cur->tbs, cur->tbs_len, cur->sig.p, (int)(cur->sig.end - cur->sig.p)))
                continue;
            found = i;
            break;
        }
        if (found < 0) {
            if (cur->sig_kind == S_NONE) return "unsupported signature algorithm in the chain";
            return depth == 0 && n == 1 ? "the certificate is not signed by a trusted authority (self-signed, or the server did not send its intermediate certificate)"
                                        : "the chain does not lead to a trusted root certificate";
        }
        used[found] = 1;
        const cert* next = &cs[found];
        if (next->is_ca == 0) return "an intermediate certificate is not a CA";
        if (now - slack > next->not_after) return "an intermediate certificate has expired";
        cur = next;
    }
    return "the certificate chain is too long";
}

const char* zx509_verify_tls(const unsigned char* leaf, int leaf_len, int scheme,
                             const unsigned char* msg, int mlen, const unsigned char* sig, int slen) {
    static cert c;
    if (!parse_cert(leaf, leaf_len, &c)) return "cannot read the site certificate";
    int kind, h;
    switch (scheme) {
        case 0x0403: kind = S_ECDSA; h = H_SHA256; if (c.key.key_type != K_EC256) return "key does not match the signature scheme"; break;
        case 0x0503: kind = S_ECDSA; h = H_SHA384; if (c.key.key_type != K_EC384) return "key does not match the signature scheme"; break;
        case 0x0804: kind = S_PSS; h = H_SHA256; break;
        case 0x0805: kind = S_PSS; h = H_SHA384; break;
        case 0x0806: kind = S_PSS; h = H_SHA512; break;
        default: return "unsupported signature scheme from the server";
    }
    const char* r = verify_with(&c.key, kind, h, msg, mlen, sig, slen);
    return r ? "the server's handshake signature is wrong" : 0;
}

static void name_attr(const u8* name, int nlen, const u8* oid, char* out, int cap) {
    out[0] = 0;
    der d = {name, name + nlen}, seq, set, atv, o, v;
    int t;
    if (!der_expect(&d, 0x30, &seq)) return;
    while (der_expect(&seq, 0x31, &set)) {
        while (der_expect(&set, 0x30, &atv)) {
            if (!der_expect(&atv, 0x06, &o) || !der_next(&atv, &t, &v, 0, 0)) continue;
            if (!oid_is(&o, oid, 3)) continue;
            int l = (int)(v.end - v.p);
            if (l > cap - 1) l = cap - 1;
            xcopy(out, v.p, (size_t)l);
            out[l] = 0;
        }
    }
}

void zx509_describe(const unsigned char* leaf, int leaf_len, char* out, int cap) {
    static cert c;
    char cn[64], org[64];
    if (!parse_cert(leaf, leaf_len, &c)) { snprintf(out, (size_t)cap, "?"); return; }
    name_attr(c.subject, c.subject_len, OID_CN, cn, sizeof cn);
    name_attr(c.issuer, c.issuer_len, OID_ORG, org, sizeof org);
    if (!org[0]) name_attr(c.issuer, c.issuer_len, OID_CN, org, sizeof org);
    snprintf(out, (size_t)cap, "%s, issued by %s", cn[0] ? cn : "?", org[0] ? org : "?");
}
