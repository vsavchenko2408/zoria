/* Показує, що бачить програма: свій pid, час роботи системи і вміст теки. */
#include "../include/zoria.h"

int main(int argc, char** argv) {
    const char* dir = argc > 1 ? argv[1] : ".";
    printf("pid %d, system uptime %ld s\n", getpid(), uptime_ms() / 1000);
    char* buf = malloc(4096);
    long n = listdir(dir, buf, 4096);
    if (n < 0) { fprintf_fd(STDERR, "cannot list %s\n", dir); return 1; }
    printf("Contents of %s:\n", dir);
    char* line = buf;
    for (long i = 0; i < n; ++i)
        if (buf[i] == '\n') {
            buf[i] = '\0';
            unsigned long size = 0; int is_dir = 0;
            char path[300];
            snprintf(path, sizeof(path), "%s/%s", dir, line);
            if (line[strlen(line) - 1] != '/') stat_file(path, &size, &is_dir);
            printf("  %-24s", line);
            if (line[strlen(line) - 1] == '/') puts("");
            else printf("  %lu bytes\n", size);
            line = buf + i + 1;
        }
    free(buf);
    return 0;
}
