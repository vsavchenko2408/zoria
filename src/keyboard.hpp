// Драйвер клавіатури PS/2 (порти 0x60/0x64). Вбудована клавіатура ThinkPad
// підключена саме так, а не через USB.
#pragma once
#include <stdint.h>

namespace keyboard {

// Спеціальні клавіші, що не мають символу (значення > 0xFF).
enum Key : int {
    KeyUp = 0x100, KeyDown, KeyLeft, KeyRight,
};

void init();
void on_irq();           // викликається з переривання IRQ1
int  get_char();         // наступний символ або -1, якщо черга порожня
bool take_interrupt();   // чи натискали Ctrl+C (і скинути прапорець)

} // namespace keyboard
