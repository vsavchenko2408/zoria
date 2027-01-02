// Віконна система Zoria: композитор (збирає кадр з вікон) і менеджер вікон
// (фокус, перетягування мишею, закриття).
//
// Як це працює:
//  * кожне вікно малює себе у СВІЙ буфер у пам'яті (рамка + вміст);
//  * композитор тримає задній буфер (back buffer) розміром з екран;
//  * коли щось змінилось, позначаємо "брудний" прямокутник, і тільки його
//    перескладаємо: фон -> вікна знизу вгору -> курсор -> копія на екран.
#pragma once
#include "lock.hpp"
#include <stdint.h>
#include "framebuffer.hpp"

namespace gui {

struct Rect {
    int64_t x = 0, y = 0, w = 0, h = 0;

    bool empty() const { return w <= 0 || h <= 0; }
    bool contains(int64_t px, int64_t py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    Rect intersect(const Rect& o) const;
    Rect unite(const Rect& o) const;
};

class Window {
public:
    static constexpr int64_t kTitleH = 28;
    static constexpr int64_t kBorder = 2;

    Window(const char* title, int64_t x, int64_t y, int64_t content_w, int64_t content_h, bool closable);
    virtual ~Window();

    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    Rect frame() const { return {x_, y_, w_, h_}; }
    Rect content_rect() const { return {x_ + kBorder, y_ + kTitleH, w_ - 2 * kBorder, h_ - kTitleH - kBorder}; }
    Rect close_button() const { return {x_ + w_ - kBorder - 26, y_ + 4, 22, 20}; }
    const char* title() const { return title_; }
    void set_title(const char* t) { title_ = t; }      // рядок має жити, поки живе вікно
    bool closable() const { return closable_; }

    // Поверхня для малювання вмісту (без рамки).
    Framebuffer& content() { return content_; }
    const Framebuffer& buffer() const { return buffer_; }

    void move_to(int64_t x, int64_t y) { x_ = x; y_ = y; }
    void draw_decorations(bool focused);

    // Зміна розміру: тягнути за правий нижній кут. Вікно саме перемальовує вміст в on_resized().
    void set_resizable(int64_t min_w, int64_t min_h) { resizable_ = true; min_w_ = min_w; min_h_ = min_h; }
    bool resizable() const { return resizable_; }
    int64_t min_content_w() const { return min_w_; }
    int64_t min_content_h() const { return min_h_; }
    Rect grip() const { return {x_ + w_ - 16, y_ + h_ - 16, 16, 16}; }
    void resize(int64_t content_w, int64_t content_h);    // лише з потоку робочого столу
    virtual void on_resized() {}

    // Що змінилось усередині (у координатах вмісту). Перевизначають нащадки.
    virtual bool take_dirty(Rect& r) { (void)r; return false; }
    virtual void on_second() {} // викликається раз на секунду

    // Події для вікон програм (у вікнах ядра нічого не роблять).
    enum MouseKind { MouseMove, MouseDown, MouseUp };
    virtual void on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t buttons) {
        (void)kind; (void)x; (void)y; (void)buttons;
    }
    // Колесо миші над вікном: steps >0 — від себе (вгору), x, y — у координатах вмісту.
    virtual void on_wheel(int steps, int64_t x, int64_t y) { (void)steps; (void)x; (void)y; }
    virtual bool wants_keys() const { return false; }  // клавіатура йде цьому вікну, коли воно у фокусі
    virtual bool desktop_keys() const { return false; } // вікно ядра: клавіші приносить робочий стіл (on_key)
    virtual void on_key(int key) { (void)key; }
    virtual bool on_close() { return false; }          // true — вікно саме обробило закриття

    bool visible = true;
    bool minimized = false;   // згорнуте кнопкою на панелі (не закрите)
    bool fitting = false;     // розмір міняє робочий стіл (fit_window), а не користувач
    bool maximized = false;   // розгорнуте на весь екран (подвійний клік по заголовку)
    Rect restore_frame;       // де було вікно до розгортання

protected:
    void mark_dirty(Rect r);
    bool dirty_ = false;
    Rect dirty_rect_;

private:
    const char* title_;
    int64_t x_, y_, w_, h_;
    bool closable_;
    bool resizable_ = false, focused_look_ = false;
    int64_t min_w_ = 0, min_h_ = 0;
    uint32_t* pixels_ = nullptr;
    Framebuffer buffer_;   // уся площа вікна
    Framebuffer content_;  // вигляд на область вмісту
};

class Desktop {
public:
    void init(Framebuffer* screen, const char* title);
    void add(Window* w);
    void raise(Window* w);
    void toggle(Window* w);
    void remove(Window* w);              // прибрати вікно зі столу (не видаляє об'єкт)
    Window* focused() const { return focused_; }
    bool keys_for_terminal() const { return !focused_ || !focused_->wants_keys(); }
    Rect screen_rect() const;
    Rect screen_rect_full() const { return {0, 0, lw(), lh()}; }   // увесь екран у логічних пікселях
    Framebuffer* screen() const { return screen_; }

    // Масштаб усього інтерфейсу у відсотках: 75, 100 або 125. Робочий стіл малюється
    // у "логічному" розмірі (екран * 100 / масштаб) і розтягується/стискається на екран.
    void set_scale(int percent);
    int scale() const { return scale_; }

    // Меню "Zoria" у лівому куті верхньої панелі. Дії виконуються поза перериваннями
    // (з update()), тож їм можна звертатися до ACPI, дисків тощо.
    using Action = void (*)();
    using ActionArg = void (*)(int);
    void add_menu_item(const char* label, Action action);   // label == nullptr — роздільник
    // Значки на робочому столі (подвійний клік — відкрити).
    enum class Icon { Terminal, Files, Web, Code, Paint, Calc, Monitor, Settings, Notes, Info,
                      Display, Power, Sound, Network, Keyboard, Startup, Images };
    // Ярлик програми (за id з add_app) на робочому столі — у першу вільну клітинку.
    void place_icon(const char* id);
    // Меню програм (кнопка "Zoria"), як у Cinnamon/KDE: категорії зліва, програми справа,
    // пошук згори, сон/перезапуск/вимкнення внизу ліворуч.
    enum Category { CatAccessories, CatDevelopment, CatInternet, CatSystem, kCategories };
    void add_app(const char* id, const char* name, const char* about, Category cat, Icon icon, Action action);
    // Ярлики, назви, сховані програми, розмір меню — зберігаються в одному тексті (файл desktop).
    int save_config(char* out, int cap);
    void load_config(const char* text, int len);
    void set_config_hook(Action save) { config_hook_ = save; }          // щось змінилось — збережіть
    using RenameHook = void (*)(int app, const char* current);
    void set_rename_hook(RenameHook fn) { rename_hook_ = fn; }          // показати вікно для нової назви
    void rename_app(int app, const char* name);                         // "" — повернути початкову
    void unhide_all_apps();
    int hidden_apps() const;
    // Права кнопка на мережі в меню Wi-Fi: fn(PopupItem.ctx).
    void set_network_context(ActionArg fn) { net_ctx_ = fn; }
    void add_session(const char* label, Action action);            // Sleep / Restart / Power off
    // Окреме меню налаштувань (кнопка-шестерня поруч із "Zoria").
    void add_settings_item(const char* label, Icon icon, Action action);
    void defer(Action action);                              // виконати пізніше з update()
    void show(Window* w);                                   // показати (якщо сховане) і підняти

    // Значок мережі в треї: його меню наповнює модуль apps (Wi-Fi, дротова мережа).
    struct PopupItem { char label[48]; ActionArg fn; int arg; bool enabled; bool separator; int icon = -1; int ctx = -1; };
    using PopupFill = int (*)(PopupItem* items, int max);
    void set_network_popup(PopupFill fill) { net_fill_ = fill; }
    // Сповіщення в правому нижньому куті (можна викликати з будь-якого потоку).
    // Клік по ньому виконує click(arg), якщо click задано.
    void notify(const char* title, const char* text, ActionArg click = nullptr, int arg = 0);

    // ---- Знімки й запис екрана ----
    // Скопіювати частину екрана (логічні пікселі) у out (w*h). pointer — малювати курсор.
    // Сповіщення в знімок не потрапляють. Межі обрізаються; повертає false, якщо нічого.
    bool capture(Rect r, bool pointer, uint32_t* out);
    // Те саме в пікселях екрана (при масштабі 125% / 75% — як на моніторі). phys — куди лягає r.
    Rect physical(Rect r) const;
    bool capture_physical(Rect r, bool pointer, uint32_t* out);
    // Вибір області (mode 1: протягнути рамку) або вікна (mode 2: клік по вікну). Esc — скасувати.
    using SelectDone = void (*)(Rect r, bool ok);
    void begin_select(int mode, SelectDone done);
    bool selecting() const { return sel_mode_ != 0; }
    // Індикатор запису на верхній панелі: час і клік — зупинити.
    void set_recording(bool on, Action stop);

    // Панелі з трею: клік по батареї або годиннику відкриває панель, яку малює модуль apps.
    // draw малює вміст; click отримує координати всередині панелі й повертає true,
    // якщо треба перемалювати. Обидва викликаються в потоці робочого столу.
    struct TrayPanel {
        int64_t w = 0, h = 0;
        void (*draw)(Framebuffer& fb) = nullptr;
        bool (*click)(int64_t x, int64_t y) = nullptr;
    };
    void set_battery_panel(const TrayPanel& p) { panels_[1] = p; }
    void set_clock_panel(const TrayPanel& p) { panels_[2] = p; }
    // Звук у треї: стан для значка (0 — звуку немає, 1 — вимкнено, 2..4 — тихо/середньо/гучно),
    // панель за кліком і колесо миші над значком (+1 / -1).
    void set_sound_tray(int (*state)(), const TrayPanel& panel, void (*wheel)(int)) {
        snd_state_ = state; panels_[3] = panel; snd_wheel_ = wheel;
    }

    using TrayState = int (*)();   // 0 — немає мережі, 1 — є пристрій без з'єднання, 2..5 — сила сигналу
    void set_network_state(TrayState f) { net_state_ = f; }

    void on_mouse(int dx, int dy, uint8_t buttons, int wheel = 0);
    void toggle_maximize(Window* w);   // виконується в update()
    // Розмір вмісту cw x ch, але не більше за робочу область монітора; вікно лишається на екрані цілком. Виконується в update().
    void fit_window(Window* w, int64_t cw, int64_t ch) { IrqGuard g; fit_ = w; fit_w_ = cw; fit_h_ = ch; }
    void on_second();          // годинник і вікна, що оновлюються щосекунди
    void update();             // зібрати зміни вікон і перемалювати брудне
    void flush_all();          // перемалювати весь екран негайно
    void redraw_all();         // перемалювати все на наступному кадрі (можна з інших потоків)
    void resize_screen(uint64_t w, uint64_t h);   // інша роздільність екрана (той самий кадр у пам'яті)
    // Розширений робочий стіл: вбудований екран pw x ph ліворуч, монітор ew x eh праворуч (ew = 0 — лише екран).
    void set_layout(int64_t pw, int64_t ph, int64_t ew, int64_t eh);
    bool extended() const { return lay_ew_ > 0; }
    int64_t bar_w() const { return lay_pw_ ? lay_pw_ * 100 / scale_ : lw(); }   // логічна ширина вбудованого екрана (верхня панель, трей)
    int64_t bar_h() const { return lay_ph_ ? lay_ph_ * 100 / scale_ : lh(); }
    Rect monitor_work(const Rect& f) const;        // робоча область монітора, на якому вікно (для "розгорнути")
    bool grab_shadow(const Rect& phys, uint32_t* out);   // запис відео: фізичні пікселі екрана з курсором

private:
    static constexpr int kMaxWindows = 16;
    static constexpr int64_t kTopBarH = 32;

    void invalidate(const Rect& r);
    int64_t lw() const { return int64_t(back_.width()); }    // логічна ширина
    int64_t lh() const { return int64_t(back_.height()); }
    void build_scale_taps();
    void present(const Rect& r);        // логічний прямокутник із заднього буфера — на екран
    void compose(const Rect& r);
    void draw_menu_button();

    // Спливне меню (і "Zoria", і мережа в треї).
    struct Popup {
        PopupItem items[16];
        Action actions[16];
        int count = 0;
        bool open = false;
        int hover = -1;
        int64_t x = 8, w = 264;
        int64_t y = -1;                  // -1 — під верхньою панеллю
        Framebuffer buf;
    };
    Rect popup_rect(const Popup& p) const;
    int popup_item_at(const Popup& p, int64_t x, int64_t y) const;
    void render_popup(Popup& p);
    void close_popup(Popup& p);
    bool popup_mouse(Popup& p, bool pressed);   // true — подію з'їло меню
    void open_network_popup();

    // Панелі трею.
    TrayPanel panels_[4];
    int panel_open_ = 0;                 // 0 — жодної, 1 — батарея, 2 — годинник, 3 — звук
    Framebuffer panel_buf_;
    Rect panel_rect() const;
    void open_panel(int which);
    void close_panel();
    void render_panel();
    static void panel_click_trampoline(int packed);
    static void sound_wheel_trampoline(int dir);

    // Сповіщення.
    Rect toast_rect() const;
    void render_toast();
    void hide_toast();
    struct Toast {
        char title[48], text[64];
        ActionArg click; int arg;
        bool pending, shown;
        uint64_t until;          // тик, коли сховати
        Framebuffer buf;
    } toast_{};

    // Панель запущених програм і трей.
    void draw_taskbar();
    void draw_tray_network();
    void draw_tray_lang();                 // "EN" / "UK" — розкладка клавіатури
    void draw_tray_sound();                // динамік із хвилями
    int64_t bat_w_ = 0;                 // ширина значка батареї з відсотками (0 — без батареї)
    bool tray_ready_ = false;
    int64_t snd_left() const { return lang_left() - kSndW; }
    int64_t lang_left() const { return tray_left() - kLangW; }
    int64_t tray_left() const;          // де починається трей (значок мережі)
    uint32_t taskbar_signature() const;
    void draw_background();
    void draw_clock();
    Window* window_at(int64_t x, int64_t y);
    void set_focus(Window* w);

    Framebuffer* screen_ = nullptr;
    Framebuffer* primary_ = nullptr;
    uint32_t* cap_full_ = nullptr;
    uint32_t* shadow_ = nullptr;       // фізичний кадр у звичайній пам'яті: з нього копіюємо на екран і в запис відео
    void copy_shadow(const Rect& p, uint32_t* out, int64_t pitch, int64_t ow, int64_t oh, int64_t ox, int64_t oy);
    void scale_shadow(Rect p, uint32_t* out, int64_t pitch, int64_t ow, int64_t oh);   // дзеркало на монітор іншого розміру (процесором)
    int64_t ext_last_w_ = 0, ext_last_h_ = 0;
    int64_t lay_pw_ = 0, lay_ph_ = 0, lay_ew_ = 0, lay_eh_ = 0;   // фізичні розміри екранів у розширеному режимі
    void* panel_row0_ = nullptr;         // справжній кадр панелі (відеопам'ять) і його крок
    uint64_t panel_pitch_ = 0;     // буфер знімка у фізичних пікселях (запис відео)   // справжній екран (screen_ буває тимчасовим буфером знімка)
    Rect prev_{0, 0, 0, 0};            // що змінилось у попередньому кадрі (для подвійного буфера)
    Rect phys_cover(const Rect& r) const;
    void present_to(uint32_t* out, int64_t pitch, int64_t ow, int64_t oh, int64_t ox, int64_t oy, const Rect& r);
    Framebuffer back_;         // задній буфер
    static constexpr int64_t kMenuButtonW = 136, kMenuItemH = 34, kMenuSepH = 10;
    static constexpr int64_t kTaskStart = 246, kNetIconW = 36, kLangW = 30, kSndW = 30;
    int (*snd_state_)() = nullptr;
    void (*snd_wheel_)(int) = nullptr;
    int snd_state_drawn_ = -2;
    Popup menu_, netpop_, setmenu_, ctx_;
    int ctx_app_ = -1, ctx_icon_ = -1;       // для чого відкрито меню правої кнопки
    Action config_hook_ = nullptr;
    RenameHook rename_hook_ = nullptr;
    ActionArg net_ctx_ = nullptr;
    void open_ctx(int64_t x, int64_t y);
    static void ctx_action(int code);       // code = дія | (номер << 4)
    void changed() { if (config_hook_ && deferred_count_ < kMaxDeferred) deferred_[deferred_count_++] = {config_hook_, nullptr, 0}; }
    int app_index(const char* id) const;
    int icon_of_app(int app) const;
    void remove_icon(int i);
    int64_t appmenu_w_ = 620, appmenu_h_ = 480;
    bool appmenu_resizing_ = false;
    // Меню програм.
    struct AppEntry { char id[16]; char name[24]; char defname[24]; char about[40]; Category cat; Icon icon; Action action; bool hidden; };
    struct SessionEntry { char label[16]; Action action; };
    AppEntry apps_[24];
    int app_count_ = 0;
    SessionEntry session_[4];
    int session_count_ = 0;
    bool appmenu_open_ = false;
    int app_cat_ = -1;                   // -1 — усі програми
    int app_top_ = 0;                    // прокрутка списку програм
    int app_hover_ = -1, cat_hover_ = -2, session_hover_ = -1;
    char search_[24] = {};
    Window* focus_before_menu_ = nullptr;
    Framebuffer appmenu_buf_;
    int app_visible_[24];
    int app_visible_count_ = 0;
    Rect appmenu_rect() const;
    void open_appmenu();
    void close_appmenu();
    void render_appmenu();
    bool appmenu_mouse(bool pressed, bool released, bool left_down);
    void appmenu_key(int key);
    void filter_apps();
    static constexpr int64_t kGearX = kMenuButtonW, kGearW = 40;
    PopupFill net_fill_ = nullptr;
    TrayState net_state_ = nullptr;
    int net_state_drawn_ = -1;
    int lang_drawn_ = -1;
    struct TaskSlot { Window* w; int64_t x, width; };
    TaskSlot tasks_[kMaxWindows] = {};
    int task_count_ = 0;
    uint32_t task_sig_ = 0;
    const char* title_ = "";
    struct Deferred { Action a; ActionArg fn; int arg; };
    static constexpr int kMaxDeferred = 8;
    Deferred deferred_[kMaxDeferred] = {};
    int deferred_count_ = 0;
    Framebuffer wallpaper_;    // фон + верхня панель
    struct DeskIcon { int app; int col, row; };
    DeskIcon icons_[24];
    int icon_count_ = 0, icon_sel_ = -1;
    int icon_press_ = -1;                    // натиснули на значок (може, потягнуть)
    int64_t icon_press_x_ = 0, icon_press_y_ = 0;
    bool icon_dragging_ = false;
    Rect drag_ghost_{0, 0, 0, 0};
    bool right_click();
    // Виділення рамкою на столі.
    bool icon_picked_[24] = {};
    bool band_active_ = false;
    // Знімки екрана: що не малювати (курсор, сповіщення), вибір області, індикатор запису.
    bool hide_cursor_ = false, no_present_ = false;
    int sel_mode_ = 0;                  // 0 — ні, 1 — область, 2 — вікно
    bool sel_drag_ = false;
    int64_t sel_x0_ = 0, sel_y0_ = 0;
    Rect sel_rect_{0, 0, 0, 0};
    SelectDone sel_done_ = nullptr;
    void select_mouse(bool pressed, bool released, bool right);
    void select_finish(bool ok);
    void select_set(const Rect& r);
    bool rec_on_ = false;
    uint64_t rec_start_ = 0;
    Action rec_stop_ = nullptr;
    int64_t rec_x_ = 0;
    static constexpr int64_t kRecW = 92;
    int64_t band_x0_ = 0, band_y0_ = 0;
    Rect band_{0, 0, 0, 0};
    int picked_count() const { int n = 0; for (int i = 0; i < icon_count_; ++i) n += icon_picked_[i]; return n; }
    void clear_picked();
    Rect icon_rect_at(int col, int row) const;
    bool icon_cell_free(int col, int row, int except) const;
    uint64_t icon_click_tick_ = 0;
    Rect icon_cell(int i) const;
    void paint_backdrop(int64_t x, int64_t y, int64_t w, int64_t h);   // фон без значків (будь-який шматок)
    void draw_icon(int i);
    bool icon_click(int64_t x, int64_t y);                // клік по порожньому столу: true, якщо по значку
    Window* windows_[kMaxWindows] = {};  // знизу вгору
    int count_ = 0;
    Window* focused_ = nullptr;

    int scale_ = 100;
    // Для кожного стовпця/рядка екрана: з яких логічних пікселів і з якими вагами брати колір.
    struct Tap { uint16_t first; uint8_t count; uint16_t w[3]; };
    Tap* taps_x_ = nullptr;
    Tap* taps_y_ = nullptr;
    int64_t pmx_ = 0, pmy_ = 0;  // курсор у пікселях екрана
    int64_t mx_ = 0, my_ = 0;  // курсор
    uint8_t buttons_ = 0;
    Window* dragging_ = nullptr;
    Window* resizing_ = nullptr;         // тягнуть за кут: показуємо рамку майбутнього розміру
    Rect resize_preview_;
    Window* fit_ = nullptr;
    int64_t fit_w_ = 0, fit_h_ = 0;
    Window* resize_apply_ = nullptr;     // відпустили — застосувати в update()
    int64_t resize_cw_ = 0, resize_ch_ = 0;
    Window* maximize_ = nullptr;         // подвійний клік по заголовку — розгорнути/повернути в update()
    Window* title_click_win_ = nullptr;  // для подвійного кліку: де й коли був попередній
    uint64_t title_click_tick_ = 0;
    int64_t title_click_x_ = 0, title_click_y_ = 0;
    Window* capture_ = nullptr;          // натиснули у вмісті — рух іде цьому вікну, поки кнопку не відпустять
    int64_t drag_dx_ = 0, drag_dy_ = 0;

    bool dirty_ = false;
    Rect dirty_rect_;
};

extern Desktop desktop;

// Значок програми будь-якого розміру (для меню й налаштувань).
void draw_icon_small(Framebuffer& fb, int64_t x, int64_t y, int64_t size, Desktop::Icon icon, Color bg);

} // namespace gui
