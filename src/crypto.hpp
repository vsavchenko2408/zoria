// Криптографія для WPA2: SHA-1, HMAC-SHA1, PBKDF2, PRF з IEEE 802.11, AES-128,
// загортання ключів AES (RFC 3394) і CCMP (AES-CCM, IEEE 802.11 розділ 12.5.3).
// Без SSE: лише цілочисельна арифметика (ядро зібране з -mno-sse).
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace crypto {

// ---- SHA-1 і HMAC ----
struct Sha1 {
    uint32_t h[5];
    uint8_t buf[64];
    uint64_t len;
    void init();
    void update(const void* data, size_t n);
    void final(uint8_t out[20]);
};
void sha1(const void* data, size_t n, uint8_t out[20]);
void sha256(const void* data, size_t n, uint8_t out[32]);
// SHA-256 частинами (для великих файлів, що не влазять у пам'ять).
struct Sha256 {
    uint32_t h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    uint8_t buf[64];
    size_t used = 0;
    uint64_t total = 0;
    void update(const void* data, size_t n);
    void final(uint8_t out[32]);
};
void hmac_sha1(const uint8_t* key, size_t key_len, const void* data, size_t n, uint8_t out[20]);
// HMAC над кількома шматками даних підряд.
void hmac_sha1_v(const uint8_t* key, size_t key_len, const void* const* parts, const size_t* lens, int count, uint8_t out[20]);

// PMK = PBKDF2-HMAC-SHA1(пароль, SSID, 4096 ітерацій, 32 байти).
void wpa_pmk(const char* passphrase, const uint8_t* ssid, size_t ssid_len, uint8_t pmk[32]);

// PRF-n з IEEE 802.11 (12.7.1.2): out_len байтів з ключа, мітки й даних.
void prf_sha1(const uint8_t* key, size_t key_len, const char* label, const uint8_t* data, size_t data_len,
              uint8_t* out, size_t out_len);

// ---- AES-128 ----
struct Aes128 {
    uint8_t rk[176];      // 11 ключів раундів по 16 байтів
    void set_key(const uint8_t key[16]);
    void encrypt(const uint8_t in[16], uint8_t out[16]) const;
    void decrypt(const uint8_t in[16], uint8_t out[16]) const;
};

// RFC 3394: розгорнути ключ (n блоків по 8 байтів з даних n+1 блоків). false — не збігся IV.
bool aes_unwrap(const uint8_t kek[16], const uint8_t* in, size_t in_len, uint8_t* out);

// CCM (M=8, L=2), як у CCMP: nonce 13 байтів, aad — додаткові дані, що автентифікуються.
// Шифрує data на місці й дописує 8 байтів MIC у mic.
void ccm_encrypt(const Aes128& aes, const uint8_t nonce[13], const uint8_t* aad, size_t aad_len,
                 uint8_t* data, size_t len, uint8_t mic[8]);
// Розшифровує на місці; false — MIC не збігся (кадр підроблений або не той ключ).
bool ccm_decrypt(const Aes128& aes, const uint8_t nonce[13], const uint8_t* aad, size_t aad_len,
                 uint8_t* data, size_t len, const uint8_t mic[8]);

} // namespace crypto
