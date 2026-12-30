// Перші "програми" робочого столу. Поки що вони живуть у ядрі;
// коли з'явиться багатозадачність, стануть окремими процесами.
#pragma once
#include "gui.hpp"
#include "console.hpp"

namespace apps {

// Термінал: вікно, у якому працює консоль і оболонка zoria>.
// Вікно терміналу: своя консоль і своя оболонка. Таких вікон може бути кілька.
class TerminalWindow : public gui::Window {
public:
    TerminalWindow(int64_t x, int64_t y, int64_t w, int64_t h);
    ~TerminalWindow() override;
    bool take_dirty(gui::Rect& r) override;
    bool on_close() override;              // закрити: оболонку зупинити, вікно прибрати
    void on_resized() override { con_->resize(); }
    void on_wheel(int steps, int64_t, int64_t) override { con_->scroll_view(steps * 3); }
    Console* con() { return con_; }
    bool closing = false;
private:
    Console* con_;
};

void open_terminal();
Console* first_terminal_console();        // консоль першого відкритого терміналу (або nullptr)
void sleep_now();                         // заснути (у своєму потоці)
bool lid_sleep();                         // чи засинати, коли закривають кришку
void set_lid_sleep(bool on);
void run_autostart();     // після старту: відкрити вибране в Settings -> Start at boot

// Системний монітор: час, час роботи, пам'ять. Оновлюється щосекунди.
class SysMonWindow : public gui::Window {
public:
    SysMonWindow(int64_t x, int64_t y);
    void on_second() override;
    bool take_dirty(gui::Rect& r) override;
};

void start_desktop(Framebuffer* screen);  // створити робочий стіл і вікна
SysMonWindow* sysmon();
const char* config_dir();                 // "/hd0p2/zoria" або "" (немає диска, куди писати)

} // namespace apps
