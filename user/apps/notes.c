/* Нотатки у файлі notes.txt у поточній теці (працює на ext2-диску).
 *   notes            показати нотатки
 *   notes add TEXT   додати рядок
 *   notes clear      видалити файл */
#include "../include/zoria.h"

int main(int argc, char** argv) {
    const char* file = "notes.txt";
    if (argc >= 3 && strcmp(argv[1], "add") == 0) {
        int fd = open(file, OPEN_APPEND);
        if (fd < 0) { fprintf_fd(STDERR, "Cannot open %s for writing (read-only disk? try cd /hd0p2)\n", file); return 1; }
        for (int i = 2; i < argc; ++i) {
            write(fd, argv[i], strlen(argv[i]));
            write(fd, i + 1 < argc ? " " : "\n", 1);
        }
        close(fd);
        puts("Saved.");
        return 0;
    }
    if (argc >= 2 && strcmp(argv[1], "clear") == 0) {
        if (remove(file) < 0) { puts("Nothing to clear."); return 1; }
        puts("Notes cleared.");
        return 0;
    }
    int fd = open(file, OPEN_READ);
    if (fd < 0) { puts("No notes yet. Add one: notes add Buy milk"); return 0; }
    char buf[512];
    long n, line = 1, at_start = 1;
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        for (long i = 0; i < n; ++i) {
            if (at_start) { printf("%2ld. ", line++); at_start = 0; }
            putchar(buf[i]);
            if (buf[i] == '\n') at_start = 1;
        }
    close(fd);
    return 0;
}
