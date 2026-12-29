/* Звук із програми: гама до-мажор синусом.
 * Зібрати:  zcc /initrd/src/sound.c -o /home/sound     Запустити:  /home/sound */
#include <stdio.h>
#include <math.h>
#include <zoria.h>

int main(void) {
    static short buf[48000 / 4 * 2];               /* чверть секунди, стерео */
    const int steps[] = {0, 2, 4, 5, 7, 9, 11, 12};
    for (int i = 0; i < 8; ++i) {
        double hz = 261.63 * pow(2.0, steps[i] / 12.0);    /* до першої октави */
        int n = 48000 / 4;
        for (int k = 0; k < n; ++k) {
            double fade = k < 200 ? k / 200.0 : (n - k < 200 ? (n - k) / 200.0 : 1.0);
            short v = (short)(sin(2 * M_PI * hz * k / 48000) * 8000 * fade);
            buf[2 * k] = buf[2 * k + 1] = v;
        }
        printf("%.0f Hz\n", hz);
        if (audio_write(buf, sizeof buf) < 0) { printf("no sound device\n"); return 1; }
    }
    return 0;
}
