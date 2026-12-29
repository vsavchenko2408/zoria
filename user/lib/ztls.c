/* ztls — клієнт TLS 1.3 (RFC 8446): X25519 + TLS_AES_128_GCM_SHA256.
 * Сертифікат сервера поки не перевіряється (див. ztls.h). */
#include "../include/ztls.h"
#include "../include/zcrypto.h"
#include "../include/zx509.h"

#define REC_MAX (16384 + 256)

struct ztls {
    ztls_io io;
    /* прийом */
    unsigned char rec[5 + REC_MAX];
    unsigned char plain[REC_MAX];
    int plain_len, plain_pos;
    /* ключі напрямків */
    aes128_ctx rkey, wkey;
    unsigned char riv[12], wiv[12];
    uint64_t rseq, wseq;
    int encrypted_read, encrypted_write;
    unsigned char s_ap[32];
    int closed;
    /* сертифікат */
    unsigned char* certmsg;           /* копія повідомлення Certificate */
    const unsigned char* leaf; int leaf_len;
    const char* cert_err;             /* NULL — ланцюжок перевірено */
    char cert_info[160];
    int have_cv;
};

static char g_cert_why[200];

static void tcopy(void* d, const void* s, size_t n) { unsigned char* a = d; const unsigned char* b = s; while (n--) *a++ = *b++; }
static void tzero(void* d, size_t n) { volatile unsigned char* a = d; while (n--) *a++ = 0; }
static void memmove_z(unsigned char* d, const unsigned char* s, int n) { for (int i = 0; i < n; ++i) d[i] = s[i]; }
static void seterr(char* err, int len, const char* msg) { if (err && len > 0) snprintf(err, (size_t)len, "%s", msg); }

/* ---- кореневі сертифікати і час ---- */
#ifdef ZTLS_HOST
static void load_roots(void) {}
static long current_time(void) { return 0; }
#else
static void load_roots(void) {
    static int tried = 0;
    if (tried) return;
    tried = 1;
    unsigned long size = 0; int dir = 0;
    if (stat_file(ZTLS_ROOTS, &size, &dir) != 0 || dir || size < 8 || size > 4000000) return;
    unsigned char* buf = (unsigned char*)malloc(size);
    int fd = open(ZTLS_ROOTS, 0);
    if (fd < 0) { free(buf); return; }
    unsigned long got = 0;
    while (got < size) { long r = read(fd, buf + got, size - got); if (r <= 0) break; got += (unsigned long)r; }
    close(fd);
    if (got != size || zx509_roots_set(buf, (long)size) < 0) free(buf);
}
static long current_time(void) { return time(0); }
#endif

/* ---- транспорт ---- */
static int send_all(ztls* t, const unsigned char* p, long n) {
    while (n > 0) {
        long r = t->io.send(t->io.ctx, p, n);
        if (r <= 0) return 0;
        p += r; n -= r;
    }
    return 1;
}
static int recv_exact(ztls* t, unsigned char* p, long n, int timeout) {
    while (n > 0) {
        long r = t->io.recv(t->io.ctx, p, n, timeout);
        if (r <= 0) return 0;
        p += r; n -= r;
    }
    return 1;
}

/* ---- ключі ---- */
static void expand_label(const unsigned char secret[32], const char* label, const unsigned char* ctx, int clen,
                         unsigned char* out, int olen) {
    unsigned char info[2 + 1 + 6 + 32 + 1 + 64];
    int n = 0, ll = (int)strlen(label);
    info[n++] = (unsigned char)(olen >> 8); info[n++] = (unsigned char)olen;
    info[n++] = (unsigned char)(6 + ll);
    tcopy(info + n, "tls13 ", 6); n += 6;
    tcopy(info + n, label, (size_t)ll); n += ll;
    info[n++] = (unsigned char)clen;
    tcopy(info + n, ctx, (size_t)clen); n += clen;
    hkdf_expand(secret, info, (size_t)n, out, (size_t)olen);
}

static void set_keys(aes128_ctx* key, unsigned char iv[12], const unsigned char secret[32]) {
    unsigned char k[16];
    expand_label(secret, "key", 0, 0, k, 16);
    expand_label(secret, "iv", 0, 0, iv, 12);
    aes128_init(key, k);
    tzero(k, 16);
}

static void make_nonce(const unsigned char iv[12], uint64_t seq, unsigned char out[12]) {
    tcopy(out, iv, 12);
    for (int i = 0; i < 8; ++i) out[11 - i] ^= (unsigned char)(seq >> (8 * i));
}

/* ---- записи ---- */
static int write_record(ztls* t, int type, const unsigned char* data, int len) {
    static unsigned char buf[5 + REC_MAX];
    if (!t->encrypted_write) {
        buf[0] = (unsigned char)type; buf[1] = 3; buf[2] = type == 22 ? 1 : 3;
        buf[3] = (unsigned char)(len >> 8); buf[4] = (unsigned char)len;
        tcopy(buf + 5, data, (size_t)len);
        return send_all(t, buf, 5 + len);
    }
    int clen = len + 1 + 16;
    buf[0] = 23; buf[1] = 3; buf[2] = 3; buf[3] = (unsigned char)(clen >> 8); buf[4] = (unsigned char)clen;
    tcopy(buf + 5, data, (size_t)len);
    buf[5 + len] = (unsigned char)type;
    unsigned char nonce[12];
    make_nonce(t->wiv, t->wseq++, nonce);
    aes_gcm_encrypt(&t->wkey, nonce, buf, 5, buf + 5, (size_t)len + 1, buf + 5 + len + 1);
    return send_all(t, buf, 5 + clen);
}

/* Прочитати один запис. Повертає тип вмісту (для зашифрованих — справжній), дані в t->plain.
 * 0 — з'єднання закрито, -1 — помилка. */
static int read_record(ztls* t, int timeout) {
    if (!recv_exact(t, t->rec, 5, timeout)) return 0;
    int type = t->rec[0], len = (t->rec[3] << 8) | t->rec[4];
    if (len > REC_MAX) return -1;
    if (!recv_exact(t, t->rec + 5, len, timeout)) return -1;
    if (type == 20) return 20;                      /* ChangeCipherSpec — лише для сумісності */
    if (!t->encrypted_read || type != 23) {
        tcopy(t->plain, t->rec + 5, (size_t)len);
        t->plain_len = len; t->plain_pos = 0;
        return type;
    }
    if (len < 17) return -1;
    unsigned char nonce[12];
    make_nonce(t->riv, t->rseq++, nonce);
    int clen = len - 16;
    tcopy(t->plain, t->rec + 5, (size_t)clen);
    if (!aes_gcm_decrypt(&t->rkey, nonce, t->rec, 5, t->plain, (size_t)clen, t->rec + 5 + clen)) return -1;
    /* Справжній тип — останній ненульовий байт. */
    int n = clen;
    while (n > 0 && t->plain[n - 1] == 0) --n;
    if (n == 0) return -1;
    type = t->plain[n - 1];
    t->plain_len = n - 1; t->plain_pos = 0;
    return type;
}

/* ---- рукостискання ---- */
static const unsigned char HRR_RANDOM[32] = {
    0xCF,0x21,0xAD,0x74,0xE5,0x9A,0x61,0x11,0xBE,0x1D,0x8C,0x02,0x1E,0x65,0xB8,0x91,
    0xC2,0xA2,0x11,0x16,0x7A,0xBB,0x8C,0x5E,0x07,0x9E,0x09,0xE2,0xC8,0xA8,0x33,0x9C};

static const char* alert_text(int code) {
    switch (code) {
        case 40: return "the server refused the handshake (handshake_failure)";
        case 70: return "the server does not support TLS 1.3 (protocol_version)";
        case 71: return "the server needs stronger settings (insufficient_security)";
        case 112: return "the server does not know this site name (unrecognized_name)";
        case 47: return "illegal_parameter";
        case 50: return "decode_error";
        case 80: return "internal_error on the server";
    }
    return "alert from the server";
}

ztls* ztls_connect(const ztls_io* io, const char* host, int flags, char* err, int errlen) {
    ztls* t = (ztls*)calloc(1, sizeof(ztls));
    if (!t) { seterr(err, errlen, "out of memory"); return 0; }
    t->io = *io;
    unsigned char priv[32], pub[32], crand[32], sid[32];
    io->random(io->ctx, priv, 32);
    io->random(io->ctx, crand, 32);
    io->random(io->ctx, sid, 32);
    x25519_base(pub, priv);

    /* ClientHello */
    static unsigned char ch[600];
    int n = 4;
    ch[n++] = 3; ch[n++] = 3;
    tcopy(ch + n, crand, 32); n += 32;
    ch[n++] = 32; tcopy(ch + n, sid, 32); n += 32;
    ch[n++] = 0; ch[n++] = 2; ch[n++] = 0x13; ch[n++] = 0x01;   /* TLS_AES_128_GCM_SHA256 */
    ch[n++] = 1; ch[n++] = 0;                                    /* без стиснення */
    int ext_at = n; n += 2;
    int hl = (int)strlen(host); if (hl > 200) hl = 200;
    /* server_name */
    ch[n++] = 0; ch[n++] = 0; ch[n++] = (unsigned char)((hl + 5) >> 8); ch[n++] = (unsigned char)(hl + 5);
    ch[n++] = (unsigned char)((hl + 3) >> 8); ch[n++] = (unsigned char)(hl + 3); ch[n++] = 0;
    ch[n++] = (unsigned char)(hl >> 8); ch[n++] = (unsigned char)hl; tcopy(ch + n, host, (size_t)hl); n += hl;
    /* supported_groups: x25519 */
    { static const unsigned char e[] = {0,10, 0,4, 0,2, 0,0x1d}; tcopy(ch + n, e, sizeof e); n += sizeof e; }
    /* signature_algorithms */
    { static const unsigned char e[] = {0,13, 0,18, 0,16, 4,3, 8,4, 4,1, 5,3, 8,5, 5,1, 8,6, 6,1};
      tcopy(ch + n, e, sizeof e); n += sizeof e; }
    /* supported_versions: TLS 1.3 */
    { static const unsigned char e[] = {0,43, 0,3, 2, 3,4}; tcopy(ch + n, e, sizeof e); n += sizeof e; }
    /* key_share */
    { static const unsigned char e[] = {0,51, 0,38, 0,36, 0,0x1d, 0,32}; tcopy(ch + n, e, sizeof e); n += sizeof e;
      tcopy(ch + n, pub, 32); n += 32; }
    int ext_len = n - ext_at - 2;
    ch[ext_at] = (unsigned char)(ext_len >> 8); ch[ext_at + 1] = (unsigned char)ext_len;
    ch[0] = 1; ch[1] = 0; ch[2] = (unsigned char)((n - 4) >> 8); ch[3] = (unsigned char)(n - 4);

    sha256_ctx transcript;
    sha256_init(&transcript);
    sha256_update(&transcript, ch, (size_t)n);
    if (!write_record(t, 22, ch, n)) { seterr(err, errlen, "could not send ClientHello"); free(t); return 0; }

    /* Повідомлення рукостискання можуть ділитися між записами — збираємо в буфер. */
    static unsigned char hs[65536];
    int hs_len = 0;
    unsigned char hs_secret[32], c_hs[32], s_hs[32], shared[32];
    int stage = 0;          /* 0 — чекаємо ServerHello, 1 — зашифрована частина */
    const char* fail = 0;
    for (;;) {
        /* Чи є в буфері ціле повідомлення? */
        while (hs_len >= 4) {
            int mlen = (hs[1] << 16) | (hs[2] << 8) | hs[3];
            if (hs_len < 4 + mlen) break;
            int mtype = hs[0];
            unsigned char* body = hs + 4;
            if (stage == 0) {
                if (mtype != 2) { fail = "expected ServerHello"; goto out; }
                if (mlen < 38) { fail = "bad ServerHello"; goto out; }
                if (!memcmp(body + 2, HRR_RANDOM, 32)) { fail = "the server asks for another key exchange (not supported yet)"; goto out; }
                int p = 34;
                int sidl = body[p++]; p += sidl;
                if (p + 3 > mlen) { fail = "bad ServerHello"; goto out; }
                int suite = (body[p] << 8) | body[p + 1]; p += 3;
                if (suite != 0x1301) { fail = "the server chose an unsupported cipher"; goto out; }
                int el = (body[p] << 8) | body[p + 1]; p += 2;
                int end = p + el, tls13 = 0, have_key = 0;
                unsigned char spub[32];
                while (p + 4 <= end && end <= mlen) {
                    int et = (body[p] << 8) | body[p + 1], elen = (body[p + 2] << 8) | body[p + 3];
                    unsigned char* ed = body + p + 4;
                    if (et == 43 && elen == 2 && ed[0] == 3 && ed[1] == 4) tls13 = 1;
                    if (et == 51 && elen >= 36 && ed[0] == 0 && ed[1] == 0x1d && ed[3] == 32) { tcopy(spub, ed + 4, 32); have_key = 1; }
                    p += 4 + elen;
                }
                if (!tls13) { fail = "the server does not speak TLS 1.3"; goto out; }
                if (!have_key) { fail = "no key from the server"; goto out; }
                sha256_update(&transcript, hs, (size_t)(4 + mlen));
                x25519(shared, priv, spub);
                /* Розклад ключів. */
                unsigned char zero[32] = {0}, early[32], derived[32], empty_hash[32], th[32];
                sha256("", 0, empty_hash);
                hkdf_extract(0, 0, zero, 32, early);
                expand_label(early, "derived", empty_hash, 32, derived, 32);
                hkdf_extract(derived, 32, shared, 32, hs_secret);
                sha256_ctx tmp = transcript; sha256_final(&tmp, th);
                expand_label(hs_secret, "c hs traffic", th, 32, c_hs, 32);
                expand_label(hs_secret, "s hs traffic", th, 32, s_hs, 32);
                set_keys(&t->rkey, t->riv, s_hs);
                t->encrypted_read = 1; t->rseq = 0;
                stage = 1;
            } else {
                if (mtype == 20 && !t->have_cv) { fail = "the server did not prove its key (no CertificateVerify)"; goto out; }
                if (mtype == 20) {                                  /* Finished сервера */
                    unsigned char fk[32], th[32], expect[32];
                    expand_label(s_hs, "finished", 0, 0, fk, 32);
                    sha256_ctx tmp = transcript; sha256_final(&tmp, th);
                    hmac_sha256(fk, 32, th, 32, expect);
                    if (mlen != 32 || memcmp(expect, body, 32)) { fail = "the server's Finished does not match"; goto out; }
                    sha256_update(&transcript, hs, (size_t)(4 + mlen));
                    /* Ключі для даних. */
                    unsigned char derived[32], master[32], empty_hash[32], zero[32] = {0}, c_ap[32];
                    sha256("", 0, empty_hash);
                    expand_label(hs_secret, "derived", empty_hash, 32, derived, 32);
                    hkdf_extract(derived, 32, zero, 32, master);
                    tmp = transcript; sha256_final(&tmp, th);
                    expand_label(master, "c ap traffic", th, 32, c_ap, 32);
                    expand_label(master, "s ap traffic", th, 32, t->s_ap, 32);
                    /* Наш Finished (ще ключами рукостискання). */
                    static const unsigned char ccs[1] = {1};
                    write_record(t, 20, ccs, 1);
                    set_keys(&t->wkey, t->wiv, c_hs);
                    t->encrypted_write = 1; t->wseq = 0;
                    unsigned char cf[4 + 32];
                    cf[0] = 20; cf[1] = 0; cf[2] = 0; cf[3] = 32;
                    expand_label(c_hs, "finished", 0, 0, fk, 32);
                    hmac_sha256(fk, 32, th, 32, cf + 4);
                    if (!write_record(t, 22, cf, 36)) { fail = "could not send Finished"; goto out; }
                    set_keys(&t->wkey, t->wiv, c_ap); t->wseq = 0;
                    set_keys(&t->rkey, t->riv, t->s_ap); t->rseq = 0;
                    tzero(c_ap, 32); tzero(master, 32); tzero(priv, 32); tzero(shared, 32);
                    /* Залишок буфера (якщо є) — уже повідомлення після рукостискання; відкидаємо. */
                    t->plain_len = t->plain_pos = 0;
                    return t;
                }
                if (mtype == 13) { fail = "the server asks for a client certificate"; goto out; }
                if (mtype == 11 && !t->certmsg) {               /* Certificate: ланцюжок сертифікатів */
                    t->certmsg = (unsigned char*)malloc((size_t)mlen + 1);
                    tcopy(t->certmsg, body, (size_t)mlen);
                    const unsigned char* certs[10]; int lens[10]; int nc = 0;
                    const unsigned char* q = t->certmsg; const unsigned char* qe = t->certmsg + mlen;
                    if (q < qe) q += 1 + q[0];                  /* certificate_request_context */
                    if (q + 3 <= qe) q += 3;                    /* довжина списку */
                    while (q + 3 <= qe && nc < 10) {
                        int cl = (q[0] << 16) | (q[1] << 8) | q[2];
                        q += 3;
                        if (q + cl > qe) break;
                        certs[nc] = q; lens[nc] = cl; ++nc;
                        q += cl;
                        if (q + 2 > qe) break;
                        q += 2 + ((q[0] << 8) | q[1]);          /* розширення запису */
                    }
                    if (!nc) { fail = "the server sent no certificate"; goto out; }
                    t->leaf = certs[0]; t->leaf_len = lens[0];
                    zx509_describe(t->leaf, t->leaf_len, t->cert_info, sizeof t->cert_info);
                    load_roots();
                    long now = io->now ? io->now : current_time();
                    t->cert_err = zx509_verify_chain(certs, lens, nc, host, now);
                    if (t->cert_err && !(flags & ZTLS_INSECURE)) {
                        snprintf(g_cert_why, sizeof g_cert_why, "certificate problem: %s", t->cert_err);
                        fail = g_cert_why; goto out;
                    }
                }
                if (mtype == 15) {                              /* CertificateVerify: підпис рукостискання */
                    if (!t->leaf || mlen < 4) { fail = "bad CertificateVerify"; goto out; }
                    int scheme = (body[0] << 8) | body[1], sl = (body[2] << 8) | body[3];
                    if (4 + sl > mlen) { fail = "bad CertificateVerify"; goto out; }
                    unsigned char content[64 + 34 + 32], th[32];
                    for (int i = 0; i < 64; ++i) content[i] = 0x20;
                    tcopy(content + 64, "TLS 1.3, server CertificateVerify", 33);
                    content[97] = 0;
                    sha256_ctx tmp = transcript; sha256_final(&tmp, th);
                    tcopy(content + 98, th, 32);
                    const char* why = zx509_verify_tls(t->leaf, t->leaf_len, scheme, content, 130, body + 4, sl);
                    if (why) { snprintf(g_cert_why, sizeof g_cert_why, "%s", why); fail = g_cert_why; goto out; }
                    t->have_cv = 1;
                }

                /* EncryptedExtensions (8), Certificate (11), CertificateVerify (15): у транскрипт. */
                sha256_update(&transcript, hs, (size_t)(4 + mlen));
            }
            memmove_z(hs, hs + 4 + mlen, hs_len - 4 - mlen);
            hs_len -= 4 + mlen;
        }
        int type = read_record(t, 15000);
        if (type == 20) continue;
        if (type == 21) {
            int code = t->plain_len >= 2 ? t->plain[1] : 0;
            fail = alert_text(code);
            goto out;
        }
        if (type != 22) { fail = type == 0 ? "the server closed the connection" : "bad record from the server"; goto out; }
        if (hs_len + t->plain_len > (int)sizeof hs) { fail = "handshake too large"; goto out; }
        tcopy(hs + hs_len, t->plain, (size_t)t->plain_len);
        hs_len += t->plain_len;
    }
out:
    seterr(err, errlen, fail);
    tzero(priv, 32);
    if (t->certmsg) free(t->certmsg);
    free(t);
    return 0;
}

long ztls_write(ztls* t, const void* buf, long len) {
    const unsigned char* p = buf;
    long left = len;
    while (left > 0) {
        int n = left > 16384 ? 16384 : (int)left;
        if (!write_record(t, 23, p, n)) return len - left ? len - left : -1;
        p += n; left -= n;
    }
    return len;
}

long ztls_read(ztls* t, void* buf, long len, int timeout_ms) {
    for (;;) {
        if (t->plain_pos < t->plain_len) {
            long n = t->plain_len - t->plain_pos;
            if (n > len) n = len;
            tcopy(buf, t->plain + t->plain_pos, (size_t)n);
            t->plain_pos += (int)n;
            return n;
        }
        if (t->closed) return 0;
        int type = read_record(t, timeout_ms);
        if (type == 0) { t->closed = 1; return 0; }
        if (type < 0) return -1;
        if (type == 23) continue;                     /* дані — повернемо на наступному колі */
        t->plain_len = t->plain_pos = 0;
        if (type == 21) { t->closed = 1; return 0; }  /* close_notify або помилка */
        if (type == 22) {
            /* NewSessionTicket ігноруємо; KeyUpdate — оновити ключ прийому. */
            if (t->plain[0] == 24) {
                unsigned char next[32];
                expand_label(t->s_ap, "traffic upd", 0, 0, next, 32);
                tcopy(t->s_ap, next, 32);
                set_keys(&t->rkey, t->riv, t->s_ap);
                t->rseq = 0;
            }
            t->plain_len = t->plain_pos = 0;
        }
    }
}

void ztls_close(ztls* t) {
    if (!t) return;
    static const unsigned char notify[2] = {1, 0};
    write_record(t, 21, notify, 2);
    if (t->certmsg) free(t->certmsg);
    tzero(t, sizeof *t);
    free(t);
}

const char* ztls_cipher(const ztls* t) { (void)t; return "TLS 1.3, AES-128-GCM, X25519"; }
const char* ztls_cert_problem(const ztls* t) { return t->cert_err; }
const char* ztls_cert_info(const ztls* t) { return t->cert_info; }

#ifndef ZTLS_HOST
/* ---- Транспорт Zoria: TCP через системні виклики, випадковість — з тремтіння таймера ---- */
typedef struct { int sock; } zio_ctx;

static long z_send(void* c, const void* b, long n) { return tcp_send(((zio_ctx*)c)->sock, b, n); }
static long z_recv(void* c, void* b, long n, int timeout) {
    long r = tcp_recv(((zio_ctx*)c)->sock, b, n, timeout);
    return r == -5 ? -1 : r;
}

static inline uint64_t rdtsc(void) { uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }

/* Ентропія: дрібні коливання тактів процесора між системними викликами (переривання,
 * планувальник, пам'ять) плюс час і лічильник, перемішані SHA-256. */
static void z_random(void* c, unsigned char* out, int n) {
    static uint64_t counter = 0;
    (void)c;
    while (n > 0) {
        sha256_ctx h;
        sha256_init(&h);
        for (int i = 0; i < 64; ++i) {
            uint64_t a = rdtsc();
            uptime_ms();
            uint64_t b = rdtsc();
            uint64_t d = b - a;
            sha256_update(&h, &d, sizeof d);
            sha256_update(&h, &b, sizeof b);
        }
        long tm = time(0);
        ++counter;
        sha256_update(&h, &tm, sizeof tm);
        sha256_update(&h, &counter, sizeof counter);
        unsigned char d[32];
        sha256_final(&h, d);
        int k = n < 32 ? n : 32;
        tcopy(out, d, (size_t)k);
        out += k; n -= k;
    }
}

typedef struct { ztls* t; zio_ctx io; } ztls_owned;

ztls* ztls_open(const unsigned char ip[4], int port, const char* host, int flags, char* err, int errlen) {
    int s = tcp_connect(ip, port, 10000);
    if (s < 0) { seterr(err, errlen, "could not connect to the server"); return 0; }
    zio_ctx* c = (zio_ctx*)malloc(sizeof(zio_ctx));
    c->sock = s;
    ztls_io io = {z_send, z_recv, z_random, c, 0};
    ztls* t = ztls_connect(&io, host, flags, err, errlen);
    if (!t) { tcp_close(s); free(c); return 0; }
    return t;
}

void ztls_close_socket(ztls* t) {
    if (!t) return;
    zio_ctx* c = (zio_ctx*)t->io.ctx;
    ztls_close(t);
    tcp_close(c->sock);
    free(c);
}
#endif
