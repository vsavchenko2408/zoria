/* zcrypto — криптографія для TLS 1.3 у програмах Zoria:
 * SHA-256 (FIPS 180-4), HMAC (RFC 2104), HKDF (RFC 5869), AES-128 (FIPS 197),
 * AES-GCM (NIST SP 800-38D), X25519 (RFC 7748; поле за мотивами TweetNaCl, суспільне надбання). */
#include "../include/zcrypto.h"

static void zc_copy(void* d, const void* s, size_t n) { unsigned char* a = d; const unsigned char* b = s; while (n--) *a++ = *b++; }
static void zc_zero(void* d, size_t n) { volatile unsigned char* a = d; while (n--) *a++ = 0; }

/* ---------------- SHA-256 ---------------- */
static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};

static uint32_t ror(uint32_t v, int n) { return (v >> n) | (v << (32 - n)); }

static void sha256_block(uint32_t h[8], const unsigned char* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = ((uint32_t)p[4*i] << 24) | (p[4*i+1] << 16) | (p[4*i+2] << 8) | p[4*i+3];
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ror(w[i-15], 7) ^ ror(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ror(w[i-2], 17) ^ ror(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],k=h[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = k + (ror(e,6) ^ ror(e,11) ^ ror(e,25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ror(a,2) ^ ror(a,13) ^ ror(a,22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=k;
}

void sha256_init(sha256_ctx* c) {
    static const uint32_t iv[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    zc_copy(c->h, iv, sizeof iv);
    c->len = 0;
}
void sha256_update(sha256_ctx* c, const void* data, size_t n) {
    const unsigned char* p = data;
    while (n) {
        size_t used = c->len % 64, take = 64 - used;
        if (take > n) take = n;
        zc_copy(c->buf + used, p, take);
        c->len += take; p += take; n -= take;
        if (c->len % 64 == 0) sha256_block(c->h, c->buf);
    }
}
void sha256_final(sha256_ctx* c, unsigned char out[32]) {
    uint64_t bits = c->len * 8;
    unsigned char pad = 0x80, z = 0;
    sha256_update(c, &pad, 1);
    while (c->len % 64 != 56) sha256_update(c, &z, 1);
    unsigned char l[8];
    for (int i = 0; i < 8; ++i) l[i] = (unsigned char)(bits >> (56 - 8*i));
    sha256_update(c, l, 8);
    for (int i = 0; i < 8; ++i) { out[4*i]=(unsigned char)(c->h[i]>>24); out[4*i+1]=(unsigned char)(c->h[i]>>16); out[4*i+2]=(unsigned char)(c->h[i]>>8); out[4*i+3]=(unsigned char)c->h[i]; }
}
void sha256(const void* data, size_t n, unsigned char out[32]) { sha256_ctx c; sha256_init(&c); sha256_update(&c, data, n); sha256_final(&c, out); }

void hmac_sha256(const unsigned char* key, size_t klen, const void* data, size_t n, unsigned char out[32]) {
    unsigned char k[64] = {0}, pad[64], inner[32];
    if (klen > 64) sha256(key, klen, k); else zc_copy(k, key, klen);
    sha256_ctx c;
    for (int i = 0; i < 64; ++i) pad[i] = k[i] ^ 0x36;
    sha256_init(&c); sha256_update(&c, pad, 64); sha256_update(&c, data, n); sha256_final(&c, inner);
    for (int i = 0; i < 64; ++i) pad[i] = k[i] ^ 0x5c;
    sha256_init(&c); sha256_update(&c, pad, 64); sha256_update(&c, inner, 32); sha256_final(&c, out);
    zc_zero(k, sizeof k);
}

void hkdf_extract(const unsigned char* salt, size_t slen, const unsigned char* ikm, size_t ilen, unsigned char prk[32]) {
    unsigned char zero[32] = {0};
    if (!salt) { salt = zero; slen = 32; }
    hmac_sha256(salt, slen, ikm, ilen, prk);
}

void hkdf_expand(const unsigned char prk[32], const unsigned char* info, size_t ilen, unsigned char* out, size_t olen) {
    unsigned char t[32], buf[32 + 300 + 1];
    size_t tlen = 0;
    for (unsigned char i = 1; olen; ++i) {
        size_t n = 0;
        zc_copy(buf, t, tlen); n += tlen;
        zc_copy(buf + n, info, ilen); n += ilen;
        buf[n++] = i;
        hmac_sha256(prk, 32, buf, n, t);
        tlen = 32;
        size_t k = olen < 32 ? olen : 32;
        zc_copy(out, t, k); out += k; olen -= k;
    }
}

/* ---------------- AES-128 (лише шифрування: для GCM більше не треба) ---------------- */
/* ---------- SHA-512 / SHA-384 (FIPS 180-4) ---------- */
static const uint64_t K512[80] = {
    0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,0x3956c25bf348b538ULL,
    0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,0xd807aa98a3030242ULL,0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,
    0xc19bf174cf692694ULL,0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,0x983e5152ee66dfabULL,
    0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL,0x142929670a0e6e70ULL,0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,
    0x53380d139d95b3dfULL,0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,0xd192e819d6ef5218ULL,
    0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,
    0x682e6ff3d6b2b8a3ULL,0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,0xca273eceea26619cULL,
    0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL,0x1b710b35131c471bULL,0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,
    0x431d67c49c100d4cULL,0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL};

static uint64_t ror64(uint64_t v, int n) { return (v >> n) | (v << (64 - n)); }

static void sha512_block(uint64_t h[8], const unsigned char* p) {
    uint64_t w[80];
    for (int i = 0; i < 16; ++i) {
        uint64_t v = 0;
        for (int k = 0; k < 8; ++k) v = (v << 8) | p[i * 8 + k];
        w[i] = v;
    }
    for (int i = 16; i < 80; ++i) {
        uint64_t s0 = ror64(w[i - 15], 1) ^ ror64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ror64(w[i - 2], 19) ^ ror64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 80; ++i) {
        uint64_t t1 = hh + (ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41)) + ((e & f) ^ (~e & g)) + K512[i] + w[i];
        uint64_t t2 = (ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39)) + ((a & b) ^ (a & c) ^ (b & c));
        hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void sha512_init(sha512_ctx* c) {
    static const uint64_t iv[8] = {0x6a09e667f3bcc908ULL,0xbb67ae8584caa73bULL,0x3c6ef372fe94f82bULL,0xa54ff53a5f1d36f1ULL,
                                   0x510e527fade682d1ULL,0x9b05688c2b3e6c1fULL,0x1f83d9abfb41bd6bULL,0x5be0cd19137e2179ULL};
    for (int i = 0; i < 8; ++i) c->h[i] = iv[i];
    c->len = 0; c->out_len = 64;
}
void sha384_init(sha512_ctx* c) {
    static const uint64_t iv[8] = {0xcbbb9d5dc1059ed8ULL,0x629a292a367cd507ULL,0x9159015a3070dd17ULL,0x152fecd8f70e5939ULL,
                                   0x67332667ffc00b31ULL,0x8eb44a8768581511ULL,0xdb0c2e0d64f98fa7ULL,0x47b5481dbefa4fa4ULL};
    for (int i = 0; i < 8; ++i) c->h[i] = iv[i];
    c->len = 0; c->out_len = 48;
}
void sha512_update(sha512_ctx* c, const void* data, size_t n) {
    const unsigned char* p = data;
    while (n--) {
        c->buf[c->len % 128] = *p++;
        if (++c->len % 128 == 0) sha512_block(c->h, c->buf);
    }
}
void sha512_final(sha512_ctx* c, unsigned char* out) {
    uint64_t bits = c->len * 8;
    unsigned char pad = 0x80;
    sha512_update(c, &pad, 1);
    pad = 0;
    while (c->len % 128 != 112) sha512_update(c, &pad, 1);
    unsigned char lenb[16] = {0};
    for (int i = 0; i < 8; ++i) lenb[15 - i] = (unsigned char)(bits >> (8 * i));
    sha512_update(c, lenb, 16);
    for (int i = 0; i < c->out_len; ++i) out[i] = (unsigned char)(c->h[i / 8] >> (56 - 8 * (i % 8)));
}
void sha512(const void* data, size_t n, unsigned char out[64]) { sha512_ctx c; sha512_init(&c); sha512_update(&c, data, n); sha512_final(&c, out); }
void sha384(const void* data, size_t n, unsigned char out[48]) { sha512_ctx c; sha384_init(&c); sha512_update(&c, data, n); sha512_final(&c, out); }

static const unsigned char SBOX[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};

static unsigned char xt(unsigned char x) { return (unsigned char)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }

void aes128_init(aes128_ctx* c, const unsigned char key[16]) {
    zc_copy(c->rk, key, 16);
    unsigned char rcon = 1;
    for (int i = 16; i < 176; i += 4) {
        unsigned char t[4] = {c->rk[i-4], c->rk[i-3], c->rk[i-2], c->rk[i-1]};
        if (i % 16 == 0) {
            unsigned char f = t[0];
            t[0] = SBOX[t[1]] ^ rcon; t[1] = SBOX[t[2]]; t[2] = SBOX[t[3]]; t[3] = SBOX[f];
            rcon = xt(rcon);
        }
        for (int j = 0; j < 4; ++j) c->rk[i+j] = c->rk[i-16+j] ^ t[j];
    }
}

void aes128_encrypt(const aes128_ctx* c, const unsigned char in[16], unsigned char out[16]) {
    unsigned char s[16], t[16];
    for (int i = 0; i < 16; ++i) s[i] = in[i] ^ c->rk[i];
    for (int r = 1; r <= 10; ++r) {
        for (int col = 0; col < 4; ++col)
            for (int row = 0; row < 4; ++row) t[4*col+row] = SBOX[s[4*((col+row)%4)+row]];
        if (r != 10)
            for (int col = 0; col < 4; ++col) {
                unsigned char a0=t[4*col],a1=t[4*col+1],a2=t[4*col+2],a3=t[4*col+3], all=a0^a1^a2^a3;
                t[4*col]=a0^all^xt(a0^a1); t[4*col+1]=a1^all^xt(a1^a2); t[4*col+2]=a2^all^xt(a2^a3); t[4*col+3]=a3^all^xt(a3^a0);
            }
        for (int i = 0; i < 16; ++i) s[i] = t[i] ^ c->rk[16*r+i];
    }
    zc_copy(out, s, 16);
}

/* ---------------- GCM ---------------- */
/* Множення в GF(2^128) (SP 800-38D, алгоритм 1). */
static void gf_mul(unsigned char x[16], const unsigned char y[16]) {
    unsigned char z[16] = {0}, v[16];
    zc_copy(v, y, 16);
    for (int i = 0; i < 128; ++i) {
        if (x[i / 8] & (0x80 >> (i % 8))) for (int k = 0; k < 16; ++k) z[k] ^= v[k];
        int lsb = v[15] & 1;
        for (int k = 15; k > 0; --k) v[k] = (unsigned char)((v[k] >> 1) | (v[k-1] << 7));
        v[0] >>= 1;
        if (lsb) v[0] ^= 0xe1;
    }
    zc_copy(x, z, 16);
}

static void ghash(const unsigned char h[16], const unsigned char* aad, size_t alen,
                  const unsigned char* c, size_t clen, unsigned char out[16]) {
    unsigned char y[16] = {0};
    for (size_t i = 0; i < alen; i += 16) {
        for (size_t k = 0; k < 16 && i + k < alen; ++k) y[k] ^= aad[i+k];
        gf_mul(y, h);
    }
    for (size_t i = 0; i < clen; i += 16) {
        for (size_t k = 0; k < 16 && i + k < clen; ++k) y[k] ^= c[i+k];
        gf_mul(y, h);
    }
    unsigned char l[16];
    uint64_t ab = (uint64_t)alen * 8, cb = (uint64_t)clen * 8;
    for (int i = 0; i < 8; ++i) { l[i] = (unsigned char)(ab >> (56 - 8*i)); l[8+i] = (unsigned char)(cb >> (56 - 8*i)); }
    for (int k = 0; k < 16; ++k) y[k] ^= l[k];
    gf_mul(y, h);
    zc_copy(out, y, 16);
}

static void gcm_ctr(const aes128_ctx* aes, const unsigned char iv[12], unsigned char* data, size_t len) {
    unsigned char ctr[16], ks[16];
    zc_copy(ctr, iv, 12);
    uint32_t n = 2;
    for (size_t i = 0; i < len; i += 16, ++n) {
        ctr[12] = (unsigned char)(n >> 24); ctr[13] = (unsigned char)(n >> 16); ctr[14] = (unsigned char)(n >> 8); ctr[15] = (unsigned char)n;
        aes128_encrypt(aes, ctr, ks);
        for (size_t k = 0; k < 16 && i + k < len; ++k) data[i+k] ^= ks[k];
    }
}

static void gcm_tag(const aes128_ctx* aes, const unsigned char iv[12], const unsigned char* aad, size_t alen,
                    const unsigned char* c, size_t clen, unsigned char tag[16]) {
    unsigned char h[16] = {0}, j0[16], s[16];
    aes128_encrypt(aes, h, h);
    ghash(h, aad, alen, c, clen, s);
    zc_copy(j0, iv, 12); j0[12] = 0; j0[13] = 0; j0[14] = 0; j0[15] = 1;
    aes128_encrypt(aes, j0, j0);
    for (int k = 0; k < 16; ++k) tag[k] = s[k] ^ j0[k];
}

void aes_gcm_encrypt(const aes128_ctx* aes, const unsigned char iv[12], const unsigned char* aad, size_t alen,
                     unsigned char* data, size_t len, unsigned char tag[16]) {
    gcm_ctr(aes, iv, data, len);
    gcm_tag(aes, iv, aad, alen, data, len, tag);
}

int aes_gcm_decrypt(const aes128_ctx* aes, const unsigned char iv[12], const unsigned char* aad, size_t alen,
                    unsigned char* data, size_t len, const unsigned char tag[16]) {
    unsigned char t[16];
    gcm_tag(aes, iv, aad, alen, data, len, t);
    unsigned char diff = 0;
    for (int k = 0; k < 16; ++k) diff |= t[k] ^ tag[k];
    if (diff) return 0;
    gcm_ctr(aes, iv, data, len);
    return 1;
}

/* ---------------- X25519 ---------------- */
typedef int64_t gf[16];
static const gf _121665 = {0xDB41, 1};

static void car25519(gf o) {
    for (int i = 0; i < 16; ++i) {
        o[i] += (1LL << 16);
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c << 16;
    }
}
static void sel25519(gf p, gf q, int b) {
    int64_t c = ~(b - 1);
    for (int i = 0; i < 16; ++i) { int64_t t = c & (p[i] ^ q[i]); p[i] ^= t; q[i] ^= t; }
}
static void pack25519(unsigned char* o, const gf n) {
    gf m, t;
    for (int i = 0; i < 16; ++i) t[i] = n[i];
    car25519(t); car25519(t); car25519(t);
    for (int j = 0; j < 2; ++j) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; ++i) { m[i] = t[i] - 0xffff - ((m[i-1] >> 16) & 1); m[i-1] &= 0xffff; }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; ++i) { o[2*i] = (unsigned char)(t[i] & 0xff); o[2*i+1] = (unsigned char)(t[i] >> 8); }
}
static void unpack25519(gf o, const unsigned char* n) {
    for (int i = 0; i < 16; ++i) o[i] = n[2*i] + ((int64_t)n[2*i+1] << 8);
    o[15] &= 0x7fff;
}
static void A(gf o, const gf a, const gf b) { for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i]; }
static void Z(gf o, const gf a, const gf b) { for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i]; }
static void M(gf o, const gf a, const gf b) {
    int64_t t[31];
    for (int i = 0; i < 31; ++i) t[i] = 0;
    for (int i = 0; i < 16; ++i) for (int j = 0; j < 16; ++j) t[i+j] += a[i] * b[j];
    for (int i = 0; i < 15; ++i) t[i] += 38 * t[i+16];
    for (int i = 0; i < 16; ++i) o[i] = t[i];
    car25519(o); car25519(o);
}
static void S(gf o, const gf a) { M(o, a, a); }
static void inv25519(gf o, const gf i) {
    gf c;
    for (int a = 0; a < 16; ++a) c[a] = i[a];
    for (int a = 253; a >= 0; --a) { S(c, c); if (a != 2 && a != 4) M(c, c, i); }
    for (int a = 0; a < 16; ++a) o[a] = c[a];
}

void x25519(unsigned char out[32], const unsigned char scalar[32], const unsigned char point[32]) {
    unsigned char z[32];
    int64_t x[80];
    gf a, b, c, d, e, f;
    for (int i = 0; i < 31; ++i) z[i] = scalar[i];
    z[31] = (scalar[31] & 127) | 64;
    z[0] &= 248;
    unpack25519(x, point);
    for (int i = 0; i < 16; ++i) { b[i] = x[i]; d[i] = a[i] = c[i] = 0; }
    a[0] = d[0] = 1;
    for (int i = 254; i >= 0; --i) {
        int r = (z[i >> 3] >> (i & 7)) & 1;
        sel25519(a, b, r); sel25519(c, d, r);
        A(e, a, c); Z(a, a, c); A(c, b, d); Z(b, b, d);
        S(d, e); S(f, a); M(a, c, a); M(c, b, e);
        A(e, a, c); Z(a, a, c); S(b, a); Z(c, d, f);
        M(a, c, _121665); A(a, a, d); M(c, c, a); M(a, d, f);
        M(d, b, x); S(b, e);
        sel25519(a, b, r); sel25519(c, d, r);
    }
    for (int i = 0; i < 16; ++i) { x[i+16] = a[i]; x[i+32] = c[i]; x[i+48] = b[i]; x[i+64] = d[i]; }
    inv25519(x + 32, x + 32);
    M(x + 16, x + 16, x + 32);
    pack25519(out, x + 16);
    zc_zero(z, sizeof z);
}

void x25519_base(unsigned char out[32], const unsigned char scalar[32]) {
    static const unsigned char nine[32] = {9};
    x25519(out, scalar, nine);
}
