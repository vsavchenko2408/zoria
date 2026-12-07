/* Навмисна помилка: запис за нульовою адресою. У захищеному режимі це вбиває
 * лише програму, а ядро і решта системи працюють далі. */
#include "../include/zoria.h"

int main(void) {
    puts("Writing to address 0 (null pointer)...");
    volatile int* p = 0;
    *p = 42;
    puts("This line is never printed.");
    return 0;
}
