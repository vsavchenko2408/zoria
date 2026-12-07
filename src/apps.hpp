// Перші "програми" робочого столу. Поки що вони живуть у ядрі;
// коли з'явиться багатозадачність, стануть окремими процесами.
#pragma once
#include "gui.hpp"

namespace apps {

// Термінал: вікно, у якому працює консоль і оболонка zoria>.
class TerminalWindow : public gui::Window {
public:
    TerminalWindow(int64_t x, int64_t y, int64_t w, int64_t h);
    bool take_dirty(gui::Rect& r) override;
};

// Системний монітор: час, час роботи, пам'ять. Оновлюється щосекунди.
class SysMonWindow : public gui::Window {
public:
    SysMonWindow(int64_t x, int64_t y);
    void on_second() override;
    bool take_dirty(gui::Rect& r) override;
};

void start_desktop(Framebuffer* screen);  // створити робочий стіл і вікна
SysMonWindow* sysmon();

} // namespace apps
