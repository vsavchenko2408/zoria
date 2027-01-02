// Драйвер відеоконтролера Intel GM45 (Mobile 4 Series, PCI 8086:2A42).
//
// BIOS відеокарти SL500 вміє максимум 1024x768, а матриця має 1280x800.
// Чипсет розтягує картинку блоком "panel fitter". Драйвер вимикає це
// розтягування і каже конвеєру (pipe), що кадр має рідний розмір матриці.
// Таймінги панелі та PLL не чіпаємо — їх уже налаштував BIOS.
//
// Адреси регістрів звірені з драйвером Linux i915 (intel_display_regs.h,
// i9xx_plane_regs.h, intel_pfit_regs.h, intel_lvds_regs.h, intel-gtt.c).
#pragma once
#include <stdint.h>

namespace gm45 {

struct Mode {
    void* address;      // віртуальна адреса нового кадру
    uint64_t width, height, pitch;
};

bool detect();               // чи є в системі GM45
void print_report();         // команда gpu: стан відеоконтролера
bool switch_to_native(Mode& out); // перемкнути на рідну роздільність матриці

// Підсвітка матриці у відсотках (5..100). remember=false — тимчасово (затемнення при простої).
bool backlight_available();
unsigned backlight_percent();
unsigned backlight_user_percent();
void set_backlight_percent(unsigned percent, bool remember);
void remember_backlight();
// Сон: копія регістрів дисплея перед S3 і відновлення після (BIOS екран не вмикає).
void save_display();
bool restore_display();
// Запасний шлях через байт LBPC (PCI 0xF4).
uint32_t cfg_read(uint8_t off);          // PCI-конфігурація відеоконтролера
void cfg_write(uint8_t off, uint32_t v);
uint8_t lbpc();
void set_lbpc(uint8_t v);

// Режим уже рідний (наприклад, після теплого перезапуску) — дати його без перемикання.
bool current_native(Mode& out);

} // namespace gm45

// ---- Прискорення відео (поверх gm45; без GM45 усе повертає "немає") -----------------------
// 1. Write-combining: запис у відеопам'ять пачками замість кожного пікселя окремо.
// 2. Подвійний буфер + vsync: малюємо в невидимий кадр, показуємо його на початку кадрової
//    паузи (DSPSURF фіксується у vblank; DSPSURFLIVE каже, коли це сталося).
// 3. Блітер (2D-рушій GM45, команди XY_*_BLT через кільце рендера): копіювання прямокутників
//    у відеопам'яті без процесора.
// 4. Зовнішній монітор VGA: EDID через GMBUS, власний розрахунок PLL і таймінгів, другий конвеєр,
//    дзеркало робочого столу.
namespace gpu {

struct Rect { int64_t x, y, w, h; };

void init(const gm45::Mode& panel);   // після перемикання в рідний режим
bool active();                         // є GM45 і init пройшов
uint64_t vram_end();                   // кінець відеопам'яті, яку ми використали (для збереження GTT перед сном)
void report();                         // команда gpu

// Подвійний буфер.
bool double_buffered();
void* back_pixels();                   // куди малювати цей кадр (той самий крок рядка, що й панель)
void flip();                           // показати намальоване на найближчому vblank
bool flip_pending();
void wait_flip(bool can_sleep);        // дочекатися показу (до ~50 мс)
void show_primary();                   // kernel panic: показати основний кадр

// Блітер. false — немає або вимкнено (тоді робить процесор).
bool blt_ok();
bool blt_copy_front_to_back(Rect r);   // фізичні пікселі
bool blt_mirror(Rect r, bool from_back);

// Зовнішній монітор.
struct ExtInfo { bool connected, on; char name[14]; int w, h, hz; int port; };
const char* port_name(int port);       // "VGA", "HDMI"
ExtInfo external();
bool ext_fb(void*& pixels, int64_t& w, int64_t& h, int64_t& pitch, int64_t& ox, int64_t& oy);
void detect_now();                     // перевірити роз'єм зараз (кнопка Detect)
struct Mode { int w, h, hz; };
int ext_modes(Mode* out, int max);     // режими підключеного монітора (з EDID)
void set_ext_mode(int w, int h);       // 0, 0 — найкращий
void ext_wanted(int& w, int& h);
void set_ext_port(int p);              // 0 — VGA, 1 — HDMI, 2 — HDMI 2, -1 — сам
int ext_port_wanted();
bool port_connected(int p);            // на роз'ємі є монітор (з режимами)
enum PortState { PortNone, PortEdid, PortEdidGpio, PortSensed, PortForced };   // як знайшли монітор; два останні — без EDID
int port_state(int p);
bool port_present(int p);              // роз'єм є на платі
const char* port_monitor(int p);       // назва монітора на роз'ємі ("" — немає)
void force_vga(bool on);               // увімкнути VGA, навіть якщо монітор не озивається
int panel_modes(Mode* out, int max);   // роздільності вбудованого екрана
Mode panel_mode();
Mode panel_target();                   // те, що зараз вмикається (або поточне)
void set_panel_mode(int w, int h);     // у фоні: екран на мить згасне
bool busy();                           // іде перемикання режиму
void start_hotplug_thread();

// Налаштування (Settings -> Display), зберігаються в конфігурації робочого столу.
struct Options { bool vsync = true, blitter = true, mirror = true, extend = false; };   // mirror — монітор увімкнено; extend — розширити стіл, а не дублювати
Options options();
void set_options(const Options& o);
const char* status_line(int which);    // 0 — WC, 1 — vsync, 2 — блітер
void before_sleep();
void after_wake();

} // namespace gpu
