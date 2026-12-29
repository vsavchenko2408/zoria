/* wifipass — вікно пароля Wi-Fi. Запускається з меню мережі в треї: "wifipass N",
 * де N — номер мережі в списку пошуку. Enter — підключитись, Esc — скасувати. */
#include "../include/zgfx.h"

#define W 420
#define H 200

static canvas cv;
static struct zwifi_net net;
static char pass[64];
static int len = 0, show = 0;

static const uint32_t C_BG = RGB(30, 28, 44), C_TEXT = RGB(230, 230, 240), C_DIM = RGB(160, 155, 190),
                      C_FIELD = RGB(20, 19, 30), C_BTN = RGB(70, 64, 96), C_ACCENT = RGB(255, 140, 60);

static void button(int x, int y, int w, const char* label, uint32_t bg) {
    gfx_fill_rect(&cv, x, y, w, 32, bg);
    gfx_text(&cv, x + (w - (int)strlen(label) * 8) / 2, y + 12, label, RGB(255, 255, 255), 1);
}

static void draw(const char* note) {
    gfx_clear(&cv, C_BG);
    gfx_text(&cv, 16, 16, "Wi-Fi password for", C_DIM, 1);
    gfx_text(&cv, 16, 32, net.ssid, C_TEXT, 2);
    /* Поле пароля: крапки або текст. */
    gfx_fill_rect(&cv, 16, 64, W - 32, 34, C_FIELD);
    gfx_rect(&cv, 16, 64, W - 32, 34, C_ACCENT);
    char shown[64];
    int n = len > 46 ? 46 : len, start = len - n;
    for (int i = 0; i < n; ++i) shown[i] = show ? pass[start + i] : '*';
    shown[n] = 0;
    gfx_text(&cv, 26, 77, shown, C_TEXT, 1);
    gfx_fill_rect(&cv, 26 + n * 8, 75, 2, 12, C_ACCENT);        /* курсор */
    gfx_text(&cv, 16, 108, note, len && len < 8 ? RGB(255, 190, 120) : C_DIM, 1);
    button(16, 148, 120, show ? "Hide" : "Show", C_BTN);
    button(W - 248, 148, 110, "Cancel", C_BTN);
    button(W - 128, 148, 112, "Connect", C_ACCENT);
    gfx_show_all(&cv);
}

static const char* hint(void) {
    if (len == 0) return "Type the password and press Enter.";
    if (len < 8) return "WPA2 passwords are at least 8 characters.";
    return "Press Enter or Connect.";
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: wifipass N\n"); return 1; }
    int index = 0;
    for (const char* p = argv[1]; *p >= '0' && *p <= '9'; ++p) index = index * 10 + (*p - '0');
    if (wifi_network(index, &net) != 0) { printf("wifipass: no such network\n"); return 1; }
    if (gfx_open(&cv, "Wi-Fi", W, H) != 0) return 1;
    draw(hint());
    struct zevent ev;
    for (;;) {
        win_event(&ev, -1);
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_MOUSE_DOWN && ev.y >= 148 && ev.y < 180) {
            if (ev.x >= 16 && ev.x < 136) { show = !show; draw(hint()); }
            else if (ev.x >= W - 248 && ev.x < W - 138) break;
            else if (ev.x >= W - 128 && ev.x < W - 16) {
                if (len >= 8) { pass[len] = 0; wifi_connect(index, pass); memset(pass, 0, sizeof pass); break; }
                draw(hint());
            }
            continue;
        }
        if (ev.type != EV_KEY) continue;
        int k = ev.key;
        if (k == 27) break;
        if (k == '\n') {
            if (len >= 8) { pass[len] = 0; wifi_connect(index, pass); memset(pass, 0, sizeof pass); break; }
            draw(hint());
            continue;
        }
        if (k == '\b') { if (len) --len; draw(hint()); continue; }
        if (k >= 32 && k < 127 && len < 63) { pass[len++] = (char)k; draw(hint()); }
    }
    memset(pass, 0, sizeof pass);
    win_close();
    return 0;
}
