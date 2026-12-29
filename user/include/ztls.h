/* ztls — клієнт TLS 1.3 (RFC 8446) для програм Zoria.
 * Обмін ключами X25519, шифр TLS_AES_128_GCM_SHA256.
 * Сертифікат сервера ПОКИ НЕ ПЕРЕВІРЯЄТЬСЯ: з'єднання зашифроване, але не захищене
 * від підміни сервера (атаки "людина посередині"). Перевірка — наступний крок. */
#ifndef ZTLS_H
#define ZTLS_H
#include "zoria.h"

typedef struct ztls ztls;

/* Транспорт: відправити/прийняти байти (як tcp_send/tcp_recv) і випадкові байти. */
typedef struct {
    long (*send)(void* ctx, const void* buf, long len);
    long (*recv)(void* ctx, void* buf, long len, int timeout_ms);   /* 0 — закрито, <0 — помилка/час */
    void (*random)(void* ctx, unsigned char* out, int n);
    void* ctx;
} ztls_io;

/* Рукостискання. NULL — помилка, опис в err. */
ztls* ztls_connect(const ztls_io* io, const char* host, char* err, int errlen);
long  ztls_write(ztls* t, const void* buf, long len);
long  ztls_read(ztls* t, void* buf, long len, int timeout_ms);       /* 0 — сервер закрив */
void  ztls_close(ztls* t);
const char* ztls_cipher(const ztls* t);

/* Для програм Zoria: TCP + TLS одним викликом (ip — з net_resolve). */
ztls* ztls_open(const unsigned char ip[4], int port, const char* host, char* err, int errlen);
void  ztls_close_socket(ztls* t);   /* закрити TLS і саме з'єднання TCP (після ztls_open) */

#endif
