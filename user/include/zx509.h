/* zx509 — перевірка сертифікатів X.509 для TLS: RSA (PKCS#1 v1.5, PSS), ECDSA (P-256, P-384),
 * ланцюжок до кореневих сертифікатів Mozilla, ім'я сайту, строк дії. */
#ifndef ZX509_H
#define ZX509_H
#include "zoria.h"

/* Сховище коренів у форматі tools/mkroots.py ("ZROOTS1\n" ...). Дані не копіюються. */
int zx509_roots_set(const unsigned char* data, long len);   /* кількість коренів, -1 — помилка формату */
int zx509_roots_count(void);

/* Перевірити ланцюжок: certs[0] — сертифікат сайту, далі — проміжні (як їх надіслав сервер).
 * now — UNIX-час. Повертає NULL, якщо все гаразд, інакше пояснення англійською. */
const char* zx509_verify_chain(const unsigned char* const* certs, const int* lens, int n,
                               const char* host, long now);

/* Підпис TLS 1.3 CertificateVerify ключем сертифіката сайту. scheme — код SignatureScheme
 * (0x0403, 0x0503, 0x0804..0x0806, 0x0401/0x0501/0x0601). NULL — підпис правильний. */
const char* zx509_verify_tls(const unsigned char* leaf, int leaf_len, int scheme,
                             const unsigned char* msg, int mlen, const unsigned char* sig, int slen);

/* Коротко про сертифікат сайту (кому видано, хто видав) — для рядка стану. */
void zx509_describe(const unsigned char* leaf, int leaf_len, char* out, int cap);

#endif
