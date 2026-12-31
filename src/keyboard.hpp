// Драйвер клавіатури PS/2 (порти 0x60/0x64). Вбудована клавіатура ThinkPad
// підключена саме так, а не через USB.
#pragma once
#include <stdint.h>

namespace keyboard {

// Символи: ASCII або код Unicode (кирилиця — 0x400 і вище, у розкладці "UK").
// Спеціальні клавіші, що не мають символу (значення 0x100..0x108, як KEY_* в abi/syscalls.h).
enum Key : int {
    KeyUp = 0x100, KeyDown, KeyLeft, KeyRight,
    KeyHome, KeyEnd, KeyDelete, KeyPageUp, KeyPageDown,
    KeyF1,                       // F1..F12 = KeyF1 .. KeyF1 + 11
};

// Чим міняти розкладку EN/UK.
enum SwitchMode { SwitchAltShift, SwitchCtrlShift, SwitchWinSpace, SwitchCaps, SwitchCount };
int switch_mode();
void set_switch_mode(int mode);
// Автоповтор: затримка 0..3 (250, 500, 750, 1000 мс), швидкість 0..2 (повільно, звичайно, швидко).
int repeat_delay();
int repeat_rate();
void set_repeat(int delay, int rate);

void init();
void reinit();           // після сну: контролер i8042 наново
void ignore_for_a_moment();   // 1/3 с не брати натискань (кінець пробудження)
void on_irq();           // викликається з переривання IRQ1
int  get_char();         // наступний символ або -1, якщо черга порожня
bool take_interrupt();   // чи натискали Ctrl+C (і скинути прапорець)
// Клавіші знімків екрана: 1 — увесь екран (PrtSc, Win+Shift+3), 2 — область (Shift+PrtSc,
// Win+Shift+4), 3 — панель знімків і запису (Win+Shift+5). 0 — нічого.
int  take_hotkey();

// Розкладка: 0 — англійська (US), 1 — українська (ЙЦУКЕН). Перемикання — Alt+Shift
// або клік по "EN"/"UK" у треї.
int  layout();
void set_layout(int l);
void toggle_layout();

// Код Unicode -> UTF-8 (до 4 байтів). Повертає кількість байтів.
int  utf8_encode(int cp, char out[4]);

} // namespace keyboard
