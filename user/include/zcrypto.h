/* zcrypto — криптографія для програм Zoria (TLS 1.3). */
#ifndef ZCRYPTO_H
#define ZCRYPTO_H
#include "zoria.h"

typedef struct { uint32_t h[8]; unsigned char buf[64]; uint64_t len; } sha256_ctx;
void sha256_init(sha256_ctx* c);
void sha256_update(sha256_ctx* c, const void* data, size_t n);
void sha256_final(sha256_ctx* c, unsigned char out[32]);
void sha256(const void* data, size_t n, unsigned char out[32]);
void hmac_sha256(const unsigned char* key, size_t klen, const void* data, size_t n, unsigned char out[32]);
void hkdf_extract(const unsigned char* salt, size_t slen, const unsigned char* ikm, size_t ilen, unsigned char prk[32]);
void hkdf_expand(const unsigned char prk[32], const unsigned char* info, size_t ilen, unsigned char* out, size_t olen);

/* SHA-512 і SHA-384 (той самий алгоритм, інші початкові значення й довжина результату). */
typedef struct { uint64_t h[8]; unsigned char buf[128]; uint64_t len; int out_len; } sha512_ctx;
void sha512_init(sha512_ctx* c);
void sha384_init(sha512_ctx* c);
void sha512_update(sha512_ctx* c, const void* data, size_t n);
void sha512_final(sha512_ctx* c, unsigned char* out);      /* 64 байти (SHA-512) або 48 (SHA-384) */
void sha512(const void* data, size_t n, unsigned char out[64]);
void sha384(const void* data, size_t n, unsigned char out[48]);

typedef struct { unsigned char rk[176]; } aes128_ctx;
void aes128_init(aes128_ctx* c, const unsigned char key[16]);
void aes128_encrypt(const aes128_ctx* c, const unsigned char in[16], unsigned char out[16]);
void aes_gcm_encrypt(const aes128_ctx* aes, const unsigned char iv[12], const unsigned char* aad, size_t alen,
                     unsigned char* data, size_t len, unsigned char tag[16]);
int  aes_gcm_decrypt(const aes128_ctx* aes, const unsigned char iv[12], const unsigned char* aad, size_t alen,
                     unsigned char* data, size_t len, const unsigned char tag[16]);   /* 1 — тег збігся */

void x25519(unsigned char out[32], const unsigned char scalar[32], const unsigned char point[32]);
void x25519_base(unsigned char out[32], const unsigned char scalar[32]);

#endif
