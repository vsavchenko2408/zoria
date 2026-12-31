/* wifipass — вікно пароля Wi-Fi.
 *   wifipass N     — підключитись до мережі N зі списку пошуку (меню мережі в треї);
 *   wifipass -s K  — новий пароль для відомої мережі K (Налаштування > Мережа);
 *   wifipass -n    — додати мережу вручну: назва й пароль (наприклад, ще до того, як вона поруч).
 * Enter — готово, Esc — скасувати, Tab — інше поле. */
#include "../include/zgfx.h"

#define W 440
#define H 250

enum { MODE_CONNECT, MODE_SAVED, MODE_NEW };

static canvas cv;
static int mode = MODE_CONNECT, index = 0;
static char ssid[33];
static int ssid_len = 0;
static char pass[64];
static int len = 0, show = 0, field = 1;     /* field: 0 — назва, 1 — пароль */
static const char* note = "";

static const uint32_t C_BG = RGB(30, 28, 44), C_TEXT = RGB(230, 230, 240), C_DIM = RGB(160, 155, 190),
                      C_FIELD = RGB(20, 19, 30), C_BTN = RGB(70, 64, 96), C_ACCENT = RGB(255, 140, 60);

#define NAME_Y 56
#define PASS_Y (mode == MODE_NEW ? 120 : 64)
#define BTN_Y (H - 52)

static void button(int x, int y, int w, const char* label, uint32_t bg) {
    gfx_fill_rect(&cv, x, y, w, 32, bg);
    gfx_text(&cv, x + (w - (int)strlen(label) * 8) / 2, y + 12, label, RGB(255, 255, 255), 1);
}

static void text_field(int y, const char* label, const char* value, int n, int hidden, int focused) {
    gfx_text(&cv, 16, y - 14, label, C_DIM, 1);
    gfx_fill_rect(&cv, 16, y, W - 32, 34, C_FIELD);
    gfx_rect(&cv, 16, y, W - 32, 34, focused ? C_ACCENT : C_BTN);
    char shown[64];
    int k = n > 48 ? 48 : n, start = n - k;
    for (int i = 0; i < k; ++i) shown[i] = hidden ? '*' : value[start + i];
    shown[k] = 0;
    gfx_text(&cv, 26, y + 13, shown, C_TEXT, 1);
    if (focused) gfx_fill_rect(&cv, 26 + k * 8, y + 11, 2, 12, C_ACCENT);
}

static const char* hint(void) {
    if (note[0]) return note;
    if (mode == MODE_NEW && ssid_len == 0) return "Type the network name, then Tab and the password.";
    if (len == 0) return "Type the password and press Enter.";
    if (len < 8) return "WPA2 passwords are at least 8 characters.";
    return mode == MODE_CONNECT ? "Press Enter or Connect." : "Press Enter or Save.";
}

static void draw(void) {
    gfx_clear(&cv, C_BG);
    if (mode == MODE_NEW) {
        gfx_text(&cv, 16, 14, "Add a Wi-Fi network", C_TEXT, 2);
        text_field(NAME_Y, "Network name (SSID)", ssid, ssid_len, 0, field == 0);
        text_field(PASS_Y, "Password", pass, len, !show, field == 1);
    } else {
        gfx_text(&cv, 16, 16, mode == MODE_SAVED ? "New Wi-Fi password for" : "Wi-Fi password for", C_DIM, 1);
        gfx_text(&cv, 16, 32, ssid, C_TEXT, 2);
        text_field(PASS_Y, "", pass, len, !show, 1);
    }
    gfx_text(&cv, 16, BTN_Y - 30, hint(), (len && len < 8) || note[0] ? RGB(255, 190, 120) : C_DIM, 1);
    button(16, BTN_Y, 120, show ? "Hide" : "Show", C_BTN);
    button(W - 248, BTN_Y, 110, "Cancel", C_BTN);
    button(W - 128, BTN_Y, 112, mode == MODE_CONNECT ? "Connect" : "Save", C_ACCENT);
    gfx_show_all(&cv);
}

/* 1 — готово (вікно закрити), 0 — ще ні. */
static int finish(void) {
    note = "";
    if (mode == MODE_NEW && ssid_len == 0) { field = 0; note = "Type the network name first."; return 0; }
    if (len < 8) { field = 1; return 0; }
    pass[len] = 0;
    int ok;
    if (mode == MODE_CONNECT) ok = wifi_connect(index, pass) == 0;
    else { ssid[ssid_len] = 0; ok = wifi_save(ssid, pass) == 0; }
    memset(pass, 0, sizeof pass);
    len = 0;
    if (!ok) { note = "Could not save. Is the Wi-Fi allowed for this program?"; return 0; }
    return 1;
}

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: wifipass N | -s K | -n\n"); return 1; }
    if (!strcmp(argv[1], "-n")) { mode = MODE_NEW; field = 0; }
    else if (!strcmp(argv[1], "-s") && argc >= 3) {
        mode = MODE_SAVED;
        for (const char* p = argv[2]; *p >= '0' && *p <= '9'; ++p) index = index * 10 + (*p - '0');
        if (wifi_saved(index, ssid) != 0) { printf("wifipass: no such known network\n"); return 1; }
    } else {
        struct zwifi_net net;
        for (const char* p = argv[1]; *p >= '0' && *p <= '9'; ++p) index = index * 10 + (*p - '0');
        if (wifi_network(index, &net) != 0) { printf("wifipass: no such network\n"); return 1; }
        memcpy(ssid, net.ssid, 33);
    }
    ssid_len = (int)strlen(ssid);
    if (gfx_open(&cv, "Wi-Fi", W, H) != 0) return 1;
    draw();
    struct zevent ev;
    for (;;) {
        win_event(&ev, -1);
        if (ev.type == EV_CLOSE) break;
        if (ev.type == EV_MOUSE_DOWN) {
            if (ev.y >= BTN_Y && ev.y < BTN_Y + 32) {
                if (ev.x >= 16 && ev.x < 136) show = !show;
                else if (ev.x >= W - 248 && ev.x < W - 138) break;
                else if (ev.x >= W - 128 && ev.x < W - 16) { if (finish()) break; }
            } else if (mode == MODE_NEW && ev.y >= NAME_Y && ev.y < NAME_Y + 34) field = 0;
            else if (ev.y >= PASS_Y && ev.y < PASS_Y + 34) field = 1;
            draw();
            continue;
        }
        if (ev.type != EV_KEY) continue;
        int k = ev.key;
        if (k == 27) break;
        if (k == '\n') { if (finish()) break; draw(); continue; }
        if (k == '\t') { if (mode == MODE_NEW) field = !field; draw(); continue; }
        note = "";
        if (field == 0 && mode == MODE_NEW) {
            if (k == '\b') { if (ssid_len) --ssid_len; }
            else if (k >= 32 && k < 127 && ssid_len < 32) ssid[ssid_len++] = (char)k;
            ssid[ssid_len] = 0;
        } else {
            if (k == '\b') { if (len) --len; }
            else if (k >= 32 && k < 127 && len < 63) pass[len++] = (char)k;
        }
        draw();
    }
    memset(pass, 0, sizeof pass);
    win_close();
    return 0;
}
