/* get — завантажити адресу (http:// або https://) і показати відповідь у терміналі.
 *   get https://example.com/        — заголовки й початок сторінки
 *   get -h https://example.com/     — лише заголовки
 *   get -k https://example.com/     — не зупинятися, якщо сертифікат не пройшов перевірку
 * HTTPS — власний TLS 1.3 Zoria з перевіркою сертифіката. */
#include "../include/zoria.h"
#include "../include/ztls.h"

static int starts(const char* s, const char* p) { while (*p) if (*s++ != *p++) return 0; return 1; }

int main(int argc, char** argv) {
    int headers_only = 0, insecure = 0;
    const char* url = 0;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-h")) headers_only = 1;
        else if (!strcmp(argv[i], "-k")) insecure = 1;
        else url = argv[i];
    }
    if (!url) { printf("usage: get [-h] [-k] https://site/path\n"); return 1; }
    int https = 0, port = 80;
    if (starts(url, "https://")) { https = 1; port = 443; url += 8; }
    else if (starts(url, "http://")) url += 7;
    char host[256]; int n = 0;
    while (*url && *url != '/' && *url != ':' && n < 255) host[n++] = *url++;
    host[n] = 0;
    if (*url == ':') { ++url; port = atoi(url); while (*url >= '0' && *url <= '9') ++url; }
    const char* path = *url ? url : "/";

    unsigned char ip[4];
    int dns = net_resolve(host, ip);
    if (dns == E_DENIED) { printf("get: not allowed to use the internet (see: perms)\n"); return 1; }
    if (dns != 0) { printf("get: cannot find %s (DNS)\n", host); return 1; }
    long t0 = uptime_ms();
    ztls* t = 0; int s = -1;
    if (https) {
        char err[160];
        t = ztls_open(ip, port, host, insecure ? ZTLS_INSECURE : 0, err, sizeof err);
        if (!t) {
            printf("get: TLS failed: %s\n", err);
            if (!strncmp(err, "certificate", 11)) printf("     (get -k ... connects anyway, without protection)\n");
            return 1;
        }
        printf("[%s, %ld ms handshake]\n", ztls_cipher(t), uptime_ms() - t0);
        if (ztls_cert_problem(t)) printf("[certificate NOT trusted: %s]\n", ztls_cert_problem(t));
        else printf("[certificate OK: %s]\n", ztls_cert_info(t));
    } else {
        s = tcp_connect(ip, port, 10000);
        if (s < 0) { printf("get: cannot connect\n"); return 1; }
    }
    char req[700];
    int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: Zoria-get/0.31\r\nConnection: close\r\n\r\n", path, host);
    if (t) ztls_write(t, req, rl); else tcp_send(s, req, rl);

    static char buf[4096];
    long total = 0, shown = 0;
    int in_body = 0, nl = 0;
    while (!(headers_only && in_body)) {      /* з -h — лише заголовки, тіло не завантажуємо */
        long r = t ? ztls_read(t, buf, sizeof buf, 15000) : tcp_recv(s, buf, sizeof buf, 15000);
        if (r <= 0) break;
        total += r;
        for (long i = 0; i < r && shown < 2500; ++i) {
            char c = buf[i];
            if (!in_body) {
                if (c == '\n') { if (nl) { in_body = 1; if (headers_only) { shown = 2500; break; } } nl = 1; }
                else if (c != '\r') nl = 0;
            }
            if (c == '\n' || c == '\t' || (unsigned char)c >= 32) { write(1, &c, 1); ++shown; }   /* UTF-8 — термінал покаже кирилицю */
        }
    }
    if (t) ztls_close_socket(t); else tcp_close(s);
    printf("\n[%ld bytes in %ld ms]\n", total, uptime_ms() - t0);
    return 0;
}
