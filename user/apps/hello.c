/* Перша програма для Zoria: працює в кільці 3 і говорить з ядром лише через системні виклики. */
#include "../include/zoria.h"

int main(int argc, char** argv) {
    printf("Hello from user space! I am process %d.\n", getpid());
    printf("I was started with %d argument(s):\n", argc);
    for (int i = 0; i < argc; ++i) printf("  argv[%d] = \"%s\"\n", i, argv[i]);

    long t = time();
    long days = t / 86400, secs = t % 86400;
    printf("Unix time: %ld (day %ld, %02ld:%02ld:%02ld UTC)\n", t, days, secs / 3600, secs / 60 % 60, secs % 60);

    char* text = malloc(64);
    snprintf(text, 64, "malloc works, address %p", text);
    puts(text);
    free(text);
    return 0;
}
