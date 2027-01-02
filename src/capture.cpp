// Знімки й запис екрана (див. capture.hpp).
#include "capture.hpp"
#include "gui.hpp"
#include "png.hpp"
#include "heap.hpp"
#include "vfs.hpp"
#include "rtc.hpp"
#include "timer.hpp"
#include "scheduler.hpp"
#include "shell.hpp"
#include "lock.hpp"

extern "C" void* memcpy(void*, const void*, size_t);

namespace capture {
namespace {

// ---- Налаштування -------------------------------------------------------------------------
struct Settings { bool mic = false; int timer = 0; bool pointer = true; int fps = 30; int size = 0; };   // size: 0 — повний, 1 — 3/4, 2 — половина
Settings g_set;

using gui::Rect;

enum Act { ANone, AShotFull, AShotArea, AShotWindow, ARecFull, ARecArea };
Act g_pending = ANone;
Rect g_pending_rect{0, 0, 0, 0};
int g_countdown = 0;

// Запис
volatile bool g_rec = false, g_rec_stop = false;
Rect g_rec_rect{0, 0, 0, 0};   // логічна область (як бачить робочий стіл)
Rect g_rec_phys{0, 0, 0, 0};   // фізичні пікселі екрана (так і пишемо відео: 1280x800, а не 1024x640)
uint64_t g_rec_last = 0;
uint32_t* g_stage = nullptr;               // кадр, перш ніж віддати програмі
uint64_t g_stage_px = 0;
char g_rec_path[96];

void copy_str(char* d, const char* s, int cap) { int i = 0; for (; s[i] && i < cap - 1; ++i) d[i] = s[i]; d[i] = 0; }
uint64_t now_ms() { return timer::ticks() * (1000 / timer::kHz); }

Rect full_screen() {
    const Rect s = gui::desktop.screen_rect();                  // робоча частина (без верхньої панелі)
    return {0, 0, s.x + s.w, s.y + s.h};
}

// Назва файлу: Screenshot-2026-12-31-035804.png (місцевий час).
void make_path(char* out, const char* dir, const char* prefix, const char* ext) {
    const rtc::DateTime t = rtc::local_now();
    int n = 0;
    auto put = [&](const char* s) { while (*s) out[n++] = *s++; };
    auto two = [&](unsigned v) { out[n++] = char('0' + v / 10 % 10); out[n++] = char('0' + v % 10); };
    put(dir); out[n++] = '/'; put(prefix); out[n++] = '-';
    out[n++] = char('0' + t.year / 1000 % 10); out[n++] = char('0' + t.year / 100 % 10); two(t.year % 100);
    out[n++] = '-'; two(t.month); out[n++] = '-'; two(t.day); out[n++] = '-';
    two(t.hour); two(t.minute); two(t.second);
    put(ext);
    out[n] = 0;
}

bool have_home() { vfs::Entry e; return vfs::stat("/home", e) && e.is_dir; }

char g_last_shot[110];
void open_last_shot(int) { shell::spawn_detached("/initrd/bin/view", g_last_shot, "/home"); }   // клік по сповіщенню — показати знімок
void open_videos(int) { shell::spawn_detached("/initrd/bin/files", "files /home/Videos", "/home"); }

// ---- Знімок: збереження у фоні (стиснення PNG — частка секунди) ---------------------------
struct ShotJob { uint32_t* px; int w, h; char path[96]; };
void shot_thread(void* arg) {
    auto* job = static_cast<ShotJob*>(arg);
    const bool ok = png::save(job->path, job->px, job->w, job->h);
    const char* name = job->path;
    for (const char* p = job->path; *p; ++p) if (*p == '/') name = p + 1;
    static char shown[64];
    copy_str(shown, name, sizeof(shown));
    copy_str(g_last_shot, "view ", sizeof(g_last_shot));
    copy_str(g_last_shot + 5, job->path, sizeof(g_last_shot) - 5);
    if (ok) gui::desktop.notify("Screenshot saved", shown, open_last_shot, 0);
    else gui::desktop.notify("Screenshot", "Could not save the picture.");
    heap::free(job->px);
    heap::free(job);
}

void take_shot(Rect r) {
    if (!have_home()) { gui::desktop.notify("Screenshot", "No disk: nowhere to save (needs /home)."); return; }
    vfs::mkdir("/home/Pictures");
    auto* job = static_cast<ShotJob*>(heap::alloc(sizeof(ShotJob)));
    const Rect p = gui::desktop.physical(r);              // знімок — у пікселях монітора
    job->px = static_cast<uint32_t*>(heap::alloc(uint64_t(p.w) * uint64_t(p.h) * 4));
    if (!job->px || p.w <= 0 || p.h <= 0 || !gui::desktop.capture_physical(r, g_set.pointer, job->px)) {
        if (job->px) heap::free(job->px);
        heap::free(job);
        gui::desktop.notify("Screenshot", "Could not take the picture.");
        return;
    }
    job->w = int(p.w); job->h = int(p.h);
    make_path(job->path, "/home/Pictures", "Screenshot", ".png");
    sched::spawn("screenshot", shot_thread, job, false);
}

// ---- Запис ---------------------------------------------------------------------------------
void stop_rec() { if (g_rec) { g_rec_stop = true; gui::desktop.notify("Screen recording", "Stopping and saving..."); } }

void start_rec(Rect r) {
    if (g_rec) { gui::desktop.notify("Screen recording", "Already recording - click the red button to stop."); return; }
    if (!have_home()) { gui::desktop.notify("Screen recording", "No disk: nowhere to save (needs /home)."); return; }
    // Відео — у справжніх пікселях екрана (за масштабу 125% логічна область менша за фізичну).
    Rect p = gui::desktop.physical(r);
    const Rect full = p;
    p.w &= ~15; p.h &= ~15;                       // кадр — кратний 16 (блоки JPEG)
    if (p.w < 64 || p.h < 64) { gui::desktop.notify("Screen recording", "The area is too small."); return; }
    vfs::mkdir("/home/Videos");
    const uint64_t px = uint64_t(full.w) * uint64_t(full.h);
    if (px > g_stage_px) {
        if (g_stage) heap::free(g_stage);
        g_stage = static_cast<uint32_t*>(heap::alloc(px * 4));
        g_stage_px = g_stage ? px : 0;
        if (!g_stage) { gui::desktop.notify("Screen recording", "Not enough memory."); return; }
    }
    make_path(g_rec_path, "/home/Videos", "Recording", ".mov");
    char args[200];
    int n = 0;
    auto put = [&](const char* s) { while (*s && n < 198) args[n++] = *s++; };
    auto num = [&](int64_t v) { char d[16]; int k = 0; do { d[k++] = char('0' + v % 10); v /= 10; } while (v); while (k) args[n++] = d[--k]; };
    put("screenrec "); num(p.x); put(" "); num(p.y); put(" "); num(p.w); put(" "); num(p.h); put(" ");
    num(g_set.fps); put(g_set.mic ? " 1" : " 0"); put(g_set.pointer ? " 1" : " 0"); put(g_set.size == 2 ? " 2 " : g_set.size == 1 ? " 1 " : " 0 ");
    put(g_rec_path);
    args[n] = 0;
    g_rec_rect = r;
    g_rec_phys = p;
    g_rec_stop = false;
    g_rec_last = now_ms();
    g_rec = true;
    if (!shell::spawn_detached("/initrd/bin/screenrec", args, "/home")) {
        g_rec = false;
        gui::desktop.notify("Screen recording", "Could not start the recorder.");
        return;
    }
    gui::desktop.set_recording(true, stop_rec);
}

void run_pending() {
    const Act a = g_pending;
    const Rect r = g_pending_rect;
    g_pending = ANone;
    if (a == AShotFull || a == AShotArea || a == AShotWindow) take_shot(r);
    else if (a == ARecFull || a == ARecArea) start_rec(r);
}

void schedule(Act a, Rect r) {
    g_pending = a;
    g_pending_rect = r;
    if (g_set.timer > 0) {
        g_countdown = g_set.timer;
        char t[32] = "Starting in   s";
        t[12] = char('0' + g_countdown / 10); t[13] = char('0' + g_countdown % 10);
        if (t[12] == '0') t[12] = ' ';
        gui::desktop.notify(a >= ARecFull ? "Screen recording" : "Screenshot", t);
        return;
    }
    gui::desktop.defer(run_pending);            // кадр без вибору області й панелі
}

Act g_select_act = ANone;
void on_selected(Rect r, bool ok) {
    if (!ok) return;
    schedule(g_select_act, r);
}

void start(Act a);

// ---- Панель (як Cmd+Shift+5) ---------------------------------------------------------------
class CaptureBar : public gui::Window {
public:
    static constexpr int64_t kW = 660, kH = 128;
    CaptureBar() : Window("Screenshot", 0, 0, kW, kH, true) { draw(); }
    bool wants_keys() const override { return true; }
    bool desktop_keys() const override { return true; }
    void on_key(int k) override { if (k == 27) hide(); }
    bool take_dirty(gui::Rect& r) override { if (!dirty_) return false; dirty_ = false; r = dirty_rect_; return true; }
    void hide() { if (visible) gui::desktop.toggle(this); }

    void draw() {
        auto& c = content();
        nb_ = 0;
        c.fill({30, 28, 44});
        int64_t x = 12;
        button(x, 10, 86, 40, "Screen", [] { start(AShotFull); }); x += 92;
        button(x, 10, 86, 40, "Window", [] { start(AShotWindow); }); x += 92;
        button(x, 10, 86, 40, "Area", [] { start(AShotArea); }); x += 100;
        c.fill_rect(uint64_t(x - 8), 14, 2, 32, {70, 64, 96});
        button(x, 10, 148, 40, "Record screen", [] { start(ARecFull); }, true); x += 154;
        button(x, 10, 132, 40, "Record area", [] { start(ARecArea); }, true);
        x = 12;
        toggle(x, 62, 104, g_set.mic ? "Mic: on" : "Mic: off", g_set.mic, [] { g_set.mic = !g_set.mic; changed(); }); x += 110;
        const char* tl = g_set.timer == 0 ? "Timer: none" : g_set.timer == 5 ? "Timer: 5 s" : "Timer: 10 s";
        toggle(x, 62, 112, tl, g_set.timer != 0, [] { g_set.timer = g_set.timer == 0 ? 5 : g_set.timer == 5 ? 10 : 0; changed(); }); x += 118;
        toggle(x, 62, 120, g_set.pointer ? "Pointer: show" : "Pointer: hide", g_set.pointer, [] { g_set.pointer = !g_set.pointer; changed(); }); x += 126;
        {
            const char* fl = g_set.fps == 60 ? "60 frames/s" : g_set.fps == 30 ? "30 frames/s" : g_set.fps == 15 ? "15 frames/s" : "10 frames/s";
            toggle(x, 62, 104, fl, g_set.fps >= 30, [] { g_set.fps = g_set.fps == 10 ? 15 : g_set.fps == 15 ? 30 : g_set.fps == 30 ? 60 : 10; changed(); }); x += 110;
        }
        {
            // Розмір відео — у справжніх пікселях екрана (для запису всього екрана).
            const gui::Rect ph = gui::desktop.physical(gui::desktop.screen_rect_full());
            const int64_t k = g_set.size == 2 ? 50 : g_set.size == 1 ? 75 : 100;
            static char sl[32];
            int n = 0;
            auto put2 = [&](const char* t) { while (*t && n < 30) sl[n++] = *t++; };
            auto num2 = [&](int64_t v) { char d[12]; int j = 0; do { d[j++] = char('0' + v % 10); v /= 10; } while (v && j < 12); while (j) sl[n++] = d[--j]; };
            put2("Size: "); num2((ph.w * k / 100) & ~15); put2("x"); num2((ph.h * k / 100) & ~15);
            sl[n] = 0;
            toggle(x, 62, 148, sl, g_set.size != 0, [] { g_set.size = (g_set.size + 1) % 3; changed(); });
        }
        c.draw_text(12, 104, "Pictures and Videos in /home.  Keys: PrtSc, Win+Shift+3 / 4 / 5", {150, 146, 180}, 1);
        mark_dirty({0, 0, kW, kH});
    }

    void on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t) override {
        if (kind != MouseDown) return;
        for (int i = 0; i < nb_; ++i)
            if (x >= b_[i].x && x < b_[i].x + b_[i].w && y >= b_[i].y && y < b_[i].y + b_[i].h) { b_[i].fn(); return; }
    }

private:
    struct Btn { int64_t x, y, w, h; void (*fn)(); };
    Btn b_[12];
    int nb_ = 0;
    static void changed();
    void button(int64_t x, int64_t y, int64_t w, int64_t h, const char* label, void (*fn)(), bool rec = false) {
        auto& c = content();
        c.fill_rect(uint64_t(x), uint64_t(y), uint64_t(w), uint64_t(h), rec ? Color{120, 40, 50} : Color{70, 64, 96});
        if (rec) c.fill_rect(uint64_t(x + 10), uint64_t(y + h / 2 - 4), 8, 8, {255, 90, 90});
        int64_t n = 0; while (label[n]) ++n;
        c.draw_text(uint64_t(x + (w - n * 8) / 2 + (rec ? 8 : 0)), uint64_t(y + (h - 8) / 2), label, {255, 255, 255}, 1);
        if (nb_ < 12) b_[nb_++] = {x, y, w, h, fn};
    }
    void toggle(int64_t x, int64_t y, int64_t w, const char* label, bool on, void (*fn)()) {
        auto& c = content();
        c.fill_rect(uint64_t(x), uint64_t(y), uint64_t(w), 28, on ? Color{255, 140, 60} : Color{52, 48, 74});
        int64_t n = 0; while (label[n]) ++n;
        c.draw_text(uint64_t(x + (w - n * 8) / 2), uint64_t(y + 10), label, {255, 255, 255}, 1);
        if (nb_ < 12) b_[nb_++] = {x, y, w, 28, fn};
    }
};

CaptureBar* g_bar = nullptr;
void (*g_save_hook)() = nullptr;
void CaptureBar::changed() { if (g_bar) g_bar->draw(); if (g_save_hook) g_save_hook(); }

void start(Act a) {
    if (g_bar) g_bar->hide();
    if (gui::desktop.selecting()) return;
    if (a == AShotArea || a == ARecArea || a == AShotWindow) {
        g_select_act = a;
        gui::desktop.begin_select(a == AShotWindow ? 2 : 1, on_selected);
        return;
    }
    schedule(a, full_screen());
}

} // namespace

void set_save_hook(void (*fn)()) { g_save_hook = fn; }

void open_bar() {
    if (!g_bar) {
        g_bar = new CaptureBar();
        gui::desktop.add(g_bar);
    } else if (!g_bar->visible) gui::desktop.toggle(g_bar);
    const Rect s = full_screen();
    const Rect f = g_bar->frame();
    g_bar->move_to((s.w - f.w) / 2, s.h - f.h - 24);
    g_bar->draw();
    gui::desktop.show(g_bar);
}

void hotkey(int which) {
    if (which == 1) { if (!gui::desktop.selecting()) { g_pending = AShotFull; g_pending_rect = full_screen(); run_pending(); } }
    else if (which == 2) start(AShotArea);
    else if (which == 3) open_bar();
}

void tick() {
    if (g_countdown > 0 && --g_countdown == 0) run_pending();
    if (g_rec && now_ms() - g_rec_last > 10000) {          // програма запису мовчить — знімаємо індикатор
        g_rec = false;
        gui::desktop.set_recording(false, nullptr);
        gui::desktop.notify("Screen recording", "The recorder stopped answering.");
    }
}

void settings_text(char* out, int cap) {
    char t[24] = "cap=";
    int n = 4;
    t[n++] = g_set.mic ? '1' : '0'; t[n++] = ',';
    t[n++] = char('0' + g_set.timer / 5); t[n++] = ',';
    t[n++] = g_set.pointer ? '1' : '0'; t[n++] = ',';
    t[n++] = g_set.fps == 60 ? '3' : g_set.fps == 30 ? '2' : g_set.fps == 15 ? '1' : '0'; t[n++] = ',';
    t[n++] = char('0' + g_set.size); t[n++] = ','; t[n++] = '2'; t[n++] = '\n'; t[n] = 0;   // 2 — версія запису
    copy_str(out, t, cap);
}

void load_settings(const char* s) {               // "m,t,p,f,h,версія" після "cap="
    int v[6] = {0, 0, 1, 0, 0, 0}, k = 0;
    for (; *s && *s != '\n' && k < 6; ++s) { if (*s == ',') { ++k; continue; } if (*s >= '0' && *s <= '9') v[k] = *s - '0'; }
    g_set.mic = v[0]; g_set.timer = v[1] == 1 ? 5 : v[1] == 2 ? 10 : 0; g_set.pointer = v[2];
    g_set.fps = v[3] == 3 ? 60 : v[3] == 2 ? 30 : v[3] == 1 ? 15 : 10;
    // До v0.57 за замовчуванням було 10 кадрів/с, і це число зберігалось саме собою з будь-яким іншим
    // налаштуванням: старий запис без версії — не вибір користувача.
    if (v[5] < 2 && g_set.fps < 30) g_set.fps = 30;
    g_set.size = v[4] <= 2 ? v[4] : 0;
}

int64_t grab(uint32_t* user_out, int64_t x, int64_t y, int64_t w, int64_t h, bool pointer) {
    if (!g_rec) return -2;
    g_rec_last = now_ms();
    if (g_rec_stop) return 1;
    if (x != g_rec_phys.x || y != g_rec_phys.y || w != g_rec_phys.w || h != g_rec_phys.h || !g_stage) return -2;
    if (pointer) {                                            // швидко: готовий фізичний кадр (курсор уже в ньому)
        if (!gui::desktop.grab_shadow(g_rec_phys, g_stage)) return -1;
        memcpy(user_out, g_stage, size_t(w * h * 4));
    } else {                                                  // без курсора — перескласти кадр (повільніше)
        if (!gui::desktop.capture_physical(g_rec_rect, pointer, g_stage)) return -1;
        const Rect full = gui::desktop.physical(g_rec_rect);  // знімок має ширину full.w; відео — w (кратна 16)
        for (int64_t row = 0; row < h; ++row) memcpy(user_out + row * w, g_stage + row * full.w, size_t(w * 4));
    }
    return 0;
}

void rec_finished(bool ok, const char* path) {
    if (!g_rec) return;
    g_rec = false;
    gui::desktop.set_recording(false, nullptr);
    if (!ok) { gui::desktop.notify("Screen recording", path && path[0] ? path : "Could not save the video."); return; }
    const char* name = g_rec_path;
    for (const char* p = g_rec_path; *p; ++p) if (*p == '/') name = p + 1;
    static char shown[64];
    copy_str(shown, name, sizeof(shown));
    if (path && path[0]) {                                // програма додала, скільки часу йшло на кадр
        int n = 0; while (shown[n]) ++n;
        if (n < 50) { shown[n++] = ','; shown[n++] = ' '; copy_str(shown + n, path, int(sizeof(shown)) - n); }
    }
    gui::desktop.notify("Screen recording saved", shown, open_videos, 0);
}

} // namespace capture
