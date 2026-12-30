/* rec — запис з мікрофона у WAV (48 кГц, 16 біт, моно).
 *   rec FILE.wav [секунд]      без числа — 10 секунд. Ctrl+C зупиняє (файл лишається правильним).
 * Потрібен дозвіл "record from the microphone". */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zoria.h>

static void put16(unsigned char* p, unsigned v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }
static void put32(unsigned char* p, unsigned v) { put16(p, v & 0xFFFF); put16(p + 2, v >> 16); }

/* Заголовок WAV із поточним розміром — переписуємо після кожного шматка, тож Ctrl+C нічого не псує. */
static void write_header(FILE* f, unsigned data_bytes) {
    unsigned char h[44];
    memcpy(h, "RIFF", 4); put32(h + 4, 36 + data_bytes); memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16); put16(h + 20, 1); put16(h + 22, 1); put32(h + 24, 48000); put32(h + 28, 96000);
    put16(h + 32, 2); put16(h + 34, 16);
    memcpy(h + 36, "data", 4); put32(h + 40, data_bytes);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, 44, f);
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: rec FILE.wav [seconds]\n"); return 1; }
    int seconds = argc > 2 ? atoi(argv[2]) : 10;
    if (seconds < 1) seconds = 1;
    if (seconds > 3600) seconds = 3600;
    FILE* f = fopen(argv[1], "wb");
    if (!f) { printf("rec: cannot create %s\n", argv[1]); return 1; }
    write_header(f, 0);
    static short buf[4800 * 2];                    /* 0,1 с стерео */
    static short mono[4800];
    unsigned total = 0, want = (unsigned)seconds * 96000;
    printf("Recording %d s to %s (Ctrl+C to stop)...\n", seconds, argv[1]);
    while (total < want) {
        long n = audio_read(buf, sizeof buf);
        if (n == E_DENIED) { printf("rec: not allowed to use the microphone\n"); break; }
        if (n == E_BUSY) { printf("rec: another program is recording\n"); break; }
        if (n < 0) { printf("rec: no microphone (see the 'sound' command)\n"); break; }
        if (n == 0) continue;
        int frames = (int)(n / 4), peak = 0;
        for (int i = 0; i < frames; ++i) {         /* стерео -> моно */
            int v = (buf[2 * i] + buf[2 * i + 1]) / 2;
            mono[i] = (short)v;
            if (v < 0) v = -v;
            if (v > peak) peak = v;
        }
        if (total + (unsigned)frames * 2 > want) frames = (int)((want - total) / 2);
        fseek(f, 44 + (long)total, SEEK_SET);
        fwrite(mono, 2, (size_t)frames, f);
        total += (unsigned)frames * 2;
        write_header(f, total);
        fflush(f);
        int sec = (int)(total / 96000);
        int bar = peak * 30 / 32768;
        char meter[32];
        for (int k = 0; k < 30; ++k) meter[k] = k < bar ? '#' : '.';
        meter[30] = 0;
        printf("\r%2d s  [%s]", sec, meter);         /* рівень звуку — видно, що мікрофон чує */
    }
    audio_read(0, 0);
    fclose(f);
    printf("\nSaved %s (%u.%u s). Play it: play %s\n", argv[1], total / 96000, total % 96000 / 9600, argv[1]);
    return 0;
}
