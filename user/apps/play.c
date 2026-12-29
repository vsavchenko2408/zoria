/* play — програвач звуку WAV (PCM 8/16/24 біт, моно або стерео, будь-яка частота).
 *   play FILE.wav      play -demo (коротка мелодія без файлу)
 * Ctrl+C у терміналі зупиняє. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <zoria.h>

#define OUT_RATE 48000

static short out[4096 * 2];
static int out_n;

static int flush_out(void) {
    if (!out_n) return 0;
    long r = audio_write(out, (long)out_n * 4);
    out_n = 0;
    if (r == E_BUSY) { printf("play: another program is playing sound\n"); return -1; }
    if (r < 0) { printf("play: no sound device (try the 'sound' command)\n"); return -1; }
    return 0;
}
static int put_frame(int l, int r) {
    out[out_n * 2] = (short)l; out[out_n * 2 + 1] = (short)r;
    if (++out_n == 4096) return flush_out();
    return 0;
}

/* Коротка мелодія для перевірки: синус з плавним загасанням. */
static int demo(void) {
    static const int notes[] = {   /* півтони від ля 440 Гц і тривалість у восьмих */
        3,2, 2,1, 3,1, 0,2,   3,2, 2,1, 3,1, 0,2,   3,2, 2,1, 3,1, 0,2,   3,2, 2,1, 3,1, 0,2,
        7,2, 5,1, 7,1, 3,2,   7,2, 5,1, 7,1, 3,2,   7,2, 5,1, 7,1, 3,2,   7,2, 5,1, 7,1, 3,2,
    };
    printf("Playing a short demo tune...\n");
    int n = (int)(sizeof notes / sizeof notes[0]) / 2;
    for (int i = 0; i < n; ++i) {
        double hz = 440.0 * pow(2.0, notes[i * 2] / 12.0);
        int frames = OUT_RATE * notes[i * 2 + 1] / 6;      /* восьма ~ 1/6 с */
        for (int k = 0; k < frames; ++k) {
            double t = (double)k / OUT_RATE;
            double env = exp(-3.0 * t) * (k < 240 ? k / 240.0 : 1.0);
            double v = sin(2 * M_PI * hz * t) * 0.6 + sin(4 * M_PI * hz * t) * 0.15;
            int s = (int)(v * env * 9000);
            if (put_frame(s, s)) return 1;
        }
    }
    return flush_out() ? 1 : 0;
}

static unsigned u16(const unsigned char* p) { return p[0] | p[1] << 8; }
static unsigned u32(const unsigned char* p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: play FILE.wav   or   play -demo\n"); return 1; }
    if (!strcmp(argv[1], "-demo")) return demo();
    FILE* f = fopen(argv[1], "rb");
    if (!f) { printf("play: cannot open %s\n", argv[1]); return 1; }
    unsigned char h[12];
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) { printf("play: not a WAV file\n"); return 1; }
    unsigned fmt = 0, ch = 0, rate = 0, bits = 0;
    long data_len = -1;
    unsigned char c[8];
    while (fread(c, 1, 8, f) == 8) {                      /* шматки: fmt, data, інші пропускаємо */
        unsigned len = u32(c + 4);
        if (!memcmp(c, "fmt ", 4)) {
            unsigned char b[40]; unsigned k = len < 40 ? len : 40;
            if (fread(b, 1, k, f) != k) break;
            fmt = u16(b); ch = u16(b + 2); rate = u32(b + 4); bits = u16(b + 14);
            if (fmt == 0xFFFE && k >= 26) fmt = u16(b + 24);   /* WAVE_FORMAT_EXTENSIBLE */
            if (len > k) fseek(f, (long)(len - k) + (len & 1), SEEK_CUR);
            else if (len & 1) fseek(f, 1, SEEK_CUR);
        } else if (!memcmp(c, "data", 4)) { data_len = len; break; }
        else fseek(f, (long)len + (len & 1), SEEK_CUR);
    }
    if (data_len < 0 || !rate || !ch) { printf("play: broken WAV file\n"); return 1; }
    if (fmt != 1 || (bits != 8 && bits != 16 && bits != 24) || ch > 2) {
        printf("play: only PCM 8/16/24-bit mono/stereo WAV is supported (this one: format %u, %u bit, %u channels)\n", fmt, bits, ch);
        return 1;
    }
    unsigned bpf = ch * (bits / 8);
    long frames = data_len / bpf;
    printf("%s: %u Hz, %u bit, %s, %ld:%02ld\n", argv[1], rate, bits, ch == 2 ? "stereo" : "mono",
           frames / rate / 60, frames / rate % 60);
    /* Перерахунок частоти до 48 кГц: лінійна інтерполяція між сусідніми кадрами. */
    static unsigned char buf[32768];
    long have = 0, pos = 0;                                /* кадрів у buf, позиція у файлі (кадри) */
    long buf_start = 0;
    double src = 0, step = (double)rate / OUT_RATE;
    int prev_l = 0, prev_r = 0, cur_l = 0, cur_r = 0;
    long cur_index = -1;
    int last_sec = -1;
    for (;;) {
        long need = (long)src + 1;                          /* потрібен кадр need (і need-1) */
        while (cur_index < need) {
            if (cur_index + 1 - buf_start >= have) {
                buf_start += have;
                long want = (long)(sizeof buf / bpf);
                if (want > frames - buf_start) want = frames - buf_start;
                if (want <= 0) goto done;
                have = (long)fread(buf, bpf, (size_t)want, f);
                if (have <= 0) goto done;
            }
            const unsigned char* p = buf + (cur_index + 1 - buf_start) * bpf;
            int l, r;
            if (bits == 8) { l = (p[0] - 128) << 8; r = ch == 2 ? (p[1] - 128) << 8 : l; }
            else if (bits == 16) { l = (short)u16(p); r = ch == 2 ? (short)u16(p + 2) : l; }
            else { l = (short)u16(p + 1); r = ch == 2 ? (short)u16(p + 4) : l; }
            prev_l = cur_l; prev_r = cur_r; cur_l = l; cur_r = r;
            ++cur_index;
        }
        double t = src - (double)(long)src;
        if (put_frame((int)(prev_l + (cur_l - prev_l) * t), (int)(prev_r + (cur_r - prev_r) * t))) return 1;
        src += step;
        pos = (long)src;
        int sec = (int)(pos / rate);
        if (sec != last_sec && sec % 10 == 0) { printf("\r%d:%02d", sec / 60, sec % 60); last_sec = sec; }
    }
done:
    flush_out();
    printf("\rdone.\n");
    fclose(f);
    return 0;
}
