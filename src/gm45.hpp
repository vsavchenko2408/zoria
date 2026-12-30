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
uint8_t lbpc();
void set_lbpc(uint8_t v);

} // namespace gm45
