/* Довга обчислювальна задача: рахує прості числа. Поки вона працює, курсор і
 * годинник живуть далі — це витісняюча багатозадачність. Ctrl+C зупиняє її. */
#include "../include/zoria.h"

int main(int argc, char** argv) {
    long limit = argc > 1 ? atoi(argv[1]) : 2000000;
    long count = 0, start = uptime_ms();
    printf("Counting primes up to %ld...\n", limit);
    for (long n = 2; n <= limit; ++n) {
        int prime = 1;
        for (long d = 2; d * d <= n; ++d) if (n % d == 0) { prime = 0; break; }
        count += prime;
        if (n % (limit / 10) == 0) printf("  %ld%%: %ld primes so far\n", n * 100 / limit, count);
    }
    printf("Found %ld primes in %ld ms.\n", count, uptime_ms() - start);
    return 0;
}
