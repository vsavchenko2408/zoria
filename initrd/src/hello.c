/* Перша програма для Зорі. Зібрати:  zcc /initrd/src/hello.c -o /home/hello
 * Запустити:  /home/hello */
#include <stdio.h>

int main(void) {
    printf("Hello from zcc! 2 + 2 = %d\n", 2 + 2);
    return 0;
}
