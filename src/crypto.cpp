#include "crypto.hpp"

namespace crypto {

namespace {

void zero(void* p, size_t n) { auto* b = static_cast<volatile uint8_t*>(p); for (size_t i = 0; i < n; ++i) b[i] = 0; }
void copy(void* d, const void* s, size_t n) {
    auto* a = static_cast<uint8_t*>(d); auto* b = static_cast<const uint8_t*>(s);
    for (size_t i = 0; i < n; ++i) a[i] = b[i];
}
uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

} // namespace

// ---- SHA-1 (FIPS 180-4) ---------------------------------------------------------------
namespace {
void sha1_block(uint32_t h[5], const uint8_t* p) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = (uint32_t(p[4 * i]) << 24) | (p[4 * i + 1] << 16) | (p[4 * i + 2] << 8) | p[4 * i + 3];
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | (~b & d);           k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d;                    k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);  k = 0x8F1BBCDC; }
        else             { f = b ^ c ^ d;                    k = 0xCA62C1D6; }
        const uint32_t t = rol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}
} // namespace

void Sha1::init() {
    h[0] = 0x67452301; h[1] = 0xEFCDAB89; h[2] = 0x98BADCFE; h[3] = 0x10325476; h[4] = 0xC3D2E1F0;
    len = 0;
}

void Sha1::update(const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (n) {
        const size_t used = len % 64;
        size_t take = 64 - used;
        if (take > n) take = n;
        copy(buf + used, p, take);
        len += take; p += take; n -= take;
        if (len % 64 == 0) sha1_block(h, buf);
    }
}

void Sha1::final(uint8_t out[20]) {
    const uint64_t bits = len * 8;
    const uint8_t pad = 0x80;
    update(&pad, 1);
    const uint8_t z = 0;
    while (len % 64 != 56) update(&z, 1);
    uint8_t l[8];
    for (int i = 0; i < 8; ++i) l[i] = uint8_t(bits >> (56 - 8 * i));
    update(l, 8);
    for (int i = 0; i < 5; ++i) {
        out[4 * i] = uint8_t(h[i] >> 24); out[4 * i + 1] = uint8_t(h[i] >> 16);
        out[4 * i + 2] = uint8_t(h[i] >> 8); out[4 * i + 3] = uint8_t(h[i]);
    }
}

void sha1(const void* data, size_t n, uint8_t out[20]) {
    Sha1 s; s.init(); s.update(data, n); s.final(out);
}

void hmac_sha1_v(const uint8_t* key, size_t key_len, const void* const* parts, const size_t* lens, int count, uint8_t out[20]) {
    uint8_t k[64] = {};
    if (key_len > 64) sha1(key, key_len, k); else copy(k, key, key_len);
    uint8_t pad[64];
    for (int i = 0; i < 64; ++i) pad[i] = uint8_t(k[i] ^ 0x36);
    Sha1 s; s.init(); s.update(pad, 64);
    for (int i = 0; i < count; ++i) s.update(parts[i], lens[i]);
    uint8_t inner[20];
    s.final(inner);
    for (int i = 0; i < 64; ++i) pad[i] = uint8_t(k[i] ^ 0x5c);
    s.init(); s.update(pad, 64); s.update(inner, 20); s.final(out);
    zero(k, sizeof(k));
}

void hmac_sha1(const uint8_t* key, size_t key_len, const void* data, size_t n, uint8_t out[20]) {
    const void* parts[1] = {data};
    const size_t lens[1] = {n};
    hmac_sha1_v(key, key_len, parts, lens, 1, out);
}

// PBKDF2 (RFC 2898) з HMAC-SHA1. Внутрішній і зовнішній стани HMAC рахуємо раз,
// бо ключ (пароль) у всіх 4096 ітераціях однаковий — так удвічі швидше.
void wpa_pmk(const char* passphrase, const uint8_t* ssid, size_t ssid_len, uint8_t pmk[32]) {
    size_t plen = 0;
    while (passphrase[plen]) ++plen;
    uint8_t k[64] = {};
    if (plen > 64) sha1(passphrase, plen, k); else copy(k, passphrase, plen);
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) { ipad[i] = uint8_t(k[i] ^ 0x36); opad[i] = uint8_t(k[i] ^ 0x5c); }
    Sha1 inner0, outer0;
    inner0.init(); inner0.update(ipad, 64);
    outer0.init(); outer0.update(opad, 64);
    auto hmac = [&](const uint8_t* msg, size_t n, uint8_t out[20]) {
        Sha1 s = inner0; s.update(msg, n);
        uint8_t in[20]; s.final(in);
        Sha1 o = outer0; o.update(in, 20); o.final(out);
    };
    for (uint32_t block = 1; block <= 2; ++block) {
        uint8_t msg[36];
        copy(msg, ssid, ssid_len);
        msg[ssid_len] = 0; msg[ssid_len + 1] = 0; msg[ssid_len + 2] = 0; msg[ssid_len + 3] = uint8_t(block);
        uint8_t u[20], t[20];
        hmac(msg, ssid_len + 4, u);
        copy(t, u, 20);
        for (int i = 1; i < 4096; ++i) {
            hmac(u, 20, u);
            for (int j = 0; j < 20; ++j) t[j] ^= u[j];
        }
        copy(pmk + (block - 1) * 20, t, block == 1 ? 20 : 12);
    }
    zero(k, sizeof(k)); zero(ipad, 64); zero(opad, 64);
}

void prf_sha1(const uint8_t* key, size_t key_len, const char* label, const uint8_t* data, size_t data_len,
              uint8_t* out, size_t out_len) {
    size_t label_len = 0;
    while (label[label_len]) ++label_len;
    const uint8_t zero_byte = 0;
    for (uint8_t i = 0; out_len; ++i) {
        const void* parts[4] = {label, &zero_byte, data, &i};
        const size_t lens[4] = {label_len, 1, data_len, 1};
        uint8_t h[20];
        hmac_sha1_v(key, key_len, parts, lens, 4, h);
        const size_t n = out_len < 20 ? out_len : 20;
        copy(out, h, n);
        out += n; out_len -= n;
    }
}

// ---- AES-128 (FIPS 197), побайтова реалізація --------------------------------------------
namespace {
const uint8_t kSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};

uint8_t g_inv_sbox[256];
bool g_inv_ready = false;

void make_inv() {
    if (g_inv_ready) return;
    for (int i = 0; i < 256; ++i) g_inv_sbox[kSbox[i]] = uint8_t(i);
    g_inv_ready = true;
}

uint8_t xtime(uint8_t x) { return uint8_t((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
uint8_t mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    while (b) { if (b & 1) r ^= a; a = xtime(a); b >>= 1; }
    return r;
}
} // namespace

void Aes128::set_key(const uint8_t key[16]) {
    make_inv();
    copy(rk, key, 16);
    uint8_t rcon = 1;
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4] = {rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1]};
        if (i % 16 == 0) {
            const uint8_t f = t[0];
            t[0] = uint8_t(kSbox[t[1]] ^ rcon); t[1] = kSbox[t[2]]; t[2] = kSbox[t[3]]; t[3] = kSbox[f];
            rcon = xtime(rcon);
        }
        for (int j = 0; j < 4; ++j) rk[i + j] = uint8_t(rk[i - 16 + j] ^ t[j]);
    }
}

void Aes128::encrypt(const uint8_t in[16], uint8_t out[16]) const {
    uint8_t s[16];
    for (int i = 0; i < 16; ++i) s[i] = uint8_t(in[i] ^ rk[i]);
    for (int round = 1; round <= 10; ++round) {
        uint8_t t[16];
        // SubBytes + ShiftRows (стан — стовпцями: s[4*c + r]).
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) t[4 * c + r] = kSbox[s[4 * ((c + r) % 4) + r]];
        if (round != 10) {
            for (int c = 0; c < 4; ++c) {   // MixColumns
                const uint8_t a0 = t[4 * c], a1 = t[4 * c + 1], a2 = t[4 * c + 2], a3 = t[4 * c + 3];
                const uint8_t all = uint8_t(a0 ^ a1 ^ a2 ^ a3);
                t[4 * c]     = uint8_t(a0 ^ all ^ xtime(uint8_t(a0 ^ a1)));
                t[4 * c + 1] = uint8_t(a1 ^ all ^ xtime(uint8_t(a1 ^ a2)));
                t[4 * c + 2] = uint8_t(a2 ^ all ^ xtime(uint8_t(a2 ^ a3)));
                t[4 * c + 3] = uint8_t(a3 ^ all ^ xtime(uint8_t(a3 ^ a0)));
            }
        }
        for (int i = 0; i < 16; ++i) s[i] = uint8_t(t[i] ^ rk[16 * round + i]);
    }
    copy(out, s, 16);
}

void Aes128::decrypt(const uint8_t in[16], uint8_t out[16]) const {
    uint8_t s[16];
    for (int i = 0; i < 16; ++i) s[i] = uint8_t(in[i] ^ rk[160 + i]);
    for (int round = 9; round >= 0; --round) {
        uint8_t t[16];
        // InvShiftRows + InvSubBytes
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) t[4 * ((c + r) % 4) + r] = g_inv_sbox[s[4 * c + r]];
        for (int i = 0; i < 16; ++i) t[i] ^= rk[16 * round + i];
        if (round != 0) {
            for (int c = 0; c < 4; ++c) {   // InvMixColumns
                const uint8_t a0 = t[4 * c], a1 = t[4 * c + 1], a2 = t[4 * c + 2], a3 = t[4 * c + 3];
                t[4 * c]     = uint8_t(mul(a0, 14) ^ mul(a1, 11) ^ mul(a2, 13) ^ mul(a3, 9));
                t[4 * c + 1] = uint8_t(mul(a0, 9) ^ mul(a1, 14) ^ mul(a2, 11) ^ mul(a3, 13));
                t[4 * c + 2] = uint8_t(mul(a0, 13) ^ mul(a1, 9) ^ mul(a2, 14) ^ mul(a3, 11));
                t[4 * c + 3] = uint8_t(mul(a0, 11) ^ mul(a1, 13) ^ mul(a2, 9) ^ mul(a3, 14));
            }
        }
        copy(s, t, 16);
    }
    copy(out, s, 16);
}

bool aes_unwrap(const uint8_t kek[16], const uint8_t* in, size_t in_len, uint8_t* out) {
    if (in_len < 24 || in_len % 8) return false;
    const size_t n = in_len / 8 - 1;
    Aes128 aes;
    aes.set_key(kek);
    uint8_t a[8];
    copy(a, in, 8);
    copy(out, in + 8, n * 8);
    for (int j = 5; j >= 0; --j) {
        for (size_t i = n; i >= 1; --i) {
            uint8_t b[16];
            copy(b, a, 8);
            const uint64_t t = uint64_t(n) * uint64_t(j) + i;
            for (int k = 0; k < 8; ++k) b[7 - k] ^= uint8_t(t >> (8 * k));
            copy(b + 8, out + (i - 1) * 8, 8);
            aes.decrypt(b, b);
            copy(a, b, 8);
            copy(out + (i - 1) * 8, b + 8, 8);
        }
    }
    for (int k = 0; k < 8; ++k) if (a[k] != 0xA6) return false;
    return true;
}

// ---- CCM (RFC 3610), M=8, L=2 -------------------------------------------------------------
namespace {
void ccm_mac(const Aes128& aes, const uint8_t nonce[13], const uint8_t* aad, size_t aad_len,
             const uint8_t* data, size_t len, uint8_t mac[16]) {
    uint8_t b[16];
    b[0] = uint8_t((aad_len ? 0x40 : 0) | (((8 - 2) / 2) << 3) | (2 - 1));
    copy(b + 1, nonce, 13);
    b[14] = uint8_t(len >> 8); b[15] = uint8_t(len);
    aes.encrypt(b, mac);
    // Додаткові дані: довжина (2 байти) + самі дані, доповнені нулями до блоку.
    if (aad_len) {
        uint8_t blk[16] = {};
        blk[0] = uint8_t(aad_len >> 8); blk[1] = uint8_t(aad_len);
        size_t pos = 2, i = 0;
        while (i < aad_len) {
            blk[pos++] = aad[i++];
            if (pos == 16 || i == aad_len) {
                for (int k = 0; k < 16; ++k) mac[k] ^= blk[k];
                aes.encrypt(mac, mac);
                zero(blk, 16);
                pos = 0;
            }
        }
    }
    for (size_t i = 0; i < len; i += 16) {
        for (size_t k = 0; k < 16 && i + k < len; ++k) mac[k] ^= data[i + k];
        aes.encrypt(mac, mac);
    }
}

void ccm_ctr(const Aes128& aes, const uint8_t nonce[13], uint8_t* data, size_t len, uint8_t s0[16]) {
    uint8_t a[16];
    a[0] = 2 - 1;
    copy(a + 1, nonce, 13);
    a[14] = 0; a[15] = 0;
    aes.encrypt(a, s0);
    uint16_t ctr = 1;
    for (size_t i = 0; i < len; i += 16, ++ctr) {
        a[14] = uint8_t(ctr >> 8); a[15] = uint8_t(ctr);
        uint8_t s[16];
        aes.encrypt(a, s);
        for (size_t k = 0; k < 16 && i + k < len; ++k) data[i + k] ^= s[k];
    }
}
} // namespace

void ccm_encrypt(const Aes128& aes, const uint8_t nonce[13], const uint8_t* aad, size_t aad_len,
                 uint8_t* data, size_t len, uint8_t mic[8]) {
    uint8_t mac[16], s0[16];
    ccm_mac(aes, nonce, aad, aad_len, data, len, mac);
    ccm_ctr(aes, nonce, data, len, s0);
    for (int k = 0; k < 8; ++k) mic[k] = uint8_t(mac[k] ^ s0[k]);
}

bool ccm_decrypt(const Aes128& aes, const uint8_t nonce[13], const uint8_t* aad, size_t aad_len,
                 uint8_t* data, size_t len, const uint8_t mic[8]) {
    uint8_t mac[16], s0[16];
    ccm_ctr(aes, nonce, data, len, s0);
    ccm_mac(aes, nonce, aad, aad_len, data, len, mac);
    uint8_t diff = 0;
    for (int k = 0; k < 8; ++k) diff |= uint8_t((mac[k] ^ s0[k]) ^ mic[k]);
    return diff == 0;
}

// ---- SHA-256 (FIPS 180-4): відбиток файлу програми для збережених дозволів ----
namespace {
const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
uint32_t ror32(uint32_t v, int n) { return (v >> n) | (v << (32 - n)); }
void sha256_block(uint32_t h[8], const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = (uint32_t(p[4*i]) << 24) | (uint32_t(p[4*i+1]) << 16) | (uint32_t(p[4*i+2]) << 8) | p[4*i+3];
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = ror32(w[i-15], 7) ^ ror32(w[i-15], 18) ^ (w[i-15] >> 3);
        const uint32_t s1 = ror32(w[i-2], 17) ^ ror32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],k=h[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t t1 = k + (ror32(e,6) ^ ror32(e,11) ^ ror32(e,25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        const uint32_t t2 = (ror32(a,2) ^ ror32(a,13) ^ ror32(a,22)) + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=k;
}
} // namespace

void Sha256::update(const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    total += n;
    if (used) {
        while (n && used < 64) { buf[used++] = *p++; --n; }
        if (used < 64) return;
        sha256_block(h, buf);
        used = 0;
    }
    while (n >= 64) { sha256_block(h, p); p += 64; n -= 64; }
    while (n) { buf[used++] = *p++; --n; }
}

void Sha256::final(uint8_t out[32]) {
    const uint64_t bits = total * 8;
    uint8_t pad = 0x80;
    update(&pad, 1);
    pad = 0;
    while (used != 56) update(&pad, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = uint8_t(bits >> (56 - 8 * i));
    update(len, 8);
    for (int i = 0; i < 8; ++i) { out[4*i] = uint8_t(h[i] >> 24); out[4*i+1] = uint8_t(h[i] >> 16); out[4*i+2] = uint8_t(h[i] >> 8); out[4*i+3] = uint8_t(h[i]); }
}

void sha256(const void* data, size_t n, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    const auto* p = static_cast<const uint8_t*>(data);
    size_t left = n;
    while (left >= 64) { sha256_block(h, p); p += 64; left -= 64; }
    uint8_t tail[128] = {};
    for (size_t i = 0; i < left; ++i) tail[i] = p[i];
    tail[left] = 0x80;
    const size_t total = left + 9 <= 64 ? 64 : 128;
    const uint64_t bits = uint64_t(n) * 8;
    for (int i = 0; i < 8; ++i) tail[total - 1 - i] = uint8_t(bits >> (8 * i));
    sha256_block(h, tail);
    if (total == 128) sha256_block(h, tail + 64);
    for (int i = 0; i < 8; ++i) { out[4*i] = uint8_t(h[i] >> 24); out[4*i+1] = uint8_t(h[i] >> 16); out[4*i+2] = uint8_t(h[i] >> 8); out[4*i+3] = uint8_t(h[i]); }
}

} // namespace crypto
