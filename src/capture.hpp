// Знімки екрана й запис екрана (як Cmd+Shift+3/4/5 у macOS).
//  PrtSc, Win+Shift+3 — знімок усього екрана; Shift+PrtSc, Win+Shift+4 — області;
//  Win+Shift+5 — панель: екран / вікно / область, запис екрана чи області, налаштування
//  (мікрофон, таймер, курсор, кадри за секунду, розмір відео).
// Знімки — PNG у /home/Pictures, відео — MOV (Motion JPEG + звук PCM) у /home/Videos.
// Запис кодує програма /initrd/bin/screenrec (на другому ядрі), кадри бере через SYS_SCREEN_GRAB.
#pragma once
#include <stdint.h>

namespace capture {

void hotkey(int which);                   // з головного циклу: keyboard::take_hotkey()
void tick();                              // раз на секунду (таймер, сторож запису)
void open_bar();                          // панель знімків (меню програм, Win+Shift+5)
void set_save_hook(void (*save)());       // налаштування змінились — зберегти (apps)

// Налаштування — рядок у файлі робочого столу ("cap=...").
void settings_text(char* out, int cap);
void load_settings(const char* s);

// Для системних викликів програми запису.
// 0 — кадр у out, 1 — пора зупинятись, <0 — помилка/немає дозволу.
int64_t grab(uint32_t* user_out, int64_t x, int64_t y, int64_t w, int64_t h, bool pointer);
void rec_finished(bool ok, const char* path);

} // namespace capture
