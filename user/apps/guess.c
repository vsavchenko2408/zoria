/* Гра "Вгадай число": перевіряє введення з клавіатури в програмі. */
#include "../include/zoria.h"

int main(void) {
    srand((unsigned)(time() ^ uptime_ms()));
    int secret = rand() % 100 + 1, tries = 0;
    char line[32];
    puts("I picked a number from 1 to 100. Can you guess it?");
    for (;;) {
        printf("Your guess: ");
        if (readline(line, sizeof(line)) == 0) continue;
        int g = atoi(line);
        ++tries;
        if (g < secret) puts("  Bigger!");
        else if (g > secret) puts("  Smaller!");
        else { printf("  Yes! %d in %d tries.\n", secret, tries); return 0; }
    }
}
