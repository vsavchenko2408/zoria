/* ztls — клієнт TLS 1.3 (RFC 8446) для програм Zoria.
 * Обмін ключами X25519, шифр TLS_AES_128_GCM_SHA256.
 * Сертифікат сервера перевіряється (zx509.c): ланцюжок до кореня Mozilla (/initrd/etc/roots.bin),
 * ім'я сайту, строк дії і підпис рукостискання. */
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
    long now;          /* UNIX-час для перевірки строку дії; 0 — взяти з системного годинника */
} ztls_io;

#define ZTLS_INSECURE 1      /* не зупинятися, якщо сертифікат не пройшов перевірку */
#define ZTLS_ROOTS "/initrd/etc/roots.bin"

/* Рукостискання. NULL — помилка, опис в err. */
ztls* ztls_connect(const ztls_io* io, const char* host, int flags, char* err, int errlen);
long  ztls_write(ztls* t, const void* buf, long len);
long  ztls_read(ztls* t, void* buf, long len, int timeout_ms);       /* 0 — сервер закрив */
void  ztls_close(ztls* t);
const char* ztls_cipher(const ztls* t);
const char* ztls_cert_problem(const ztls* t);   /* NULL — сертифікат перевірено (інакше лише з ZTLS_INSECURE) */
const char* ztls_cert_info(const ztls* t);      /* "кому видано, хто видав" */

/* Для програм Zoria: TCP + TLS одним викликом (ip — з net_resolve). */
ztls* ztls_open(const unsigned char ip[4], int port, const char* host, int flags, char* err, int errlen);
void  ztls_close_socket(ztls* t);   /* закрити TLS і саме з'єднання TCP (після ztls_open) */

#endif
