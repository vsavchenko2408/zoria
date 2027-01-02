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
void close_terminal(void* window);        // exit у терміналі
Console* first_terminal_console();        // консоль першого відкритого терміналу (або nullptr)
void sleep_now();                         // заснути (у своєму потоці)
bool lid_sleep();                         // чи засинати, коли закривають кришку
void set_lid_sleep(bool on);
void run_autostart();     // після старту: відкрити вибране в Settings -> Start at boot

// Системний монітор: час, час роботи, пам'ять. Оновлюється щосекунди.
// Системний монітор: зведення (час, пам'ять, процесор, батарея) і список програм або потоків,
// які можна закрити чи зупинити.
class SysMonWindow : public gui::Window {
public:
    static constexpr int64_t kW = 560, kH = 470;
    SysMonWindow(int64_t x, int64_t y);
    void on_second() override;
    bool take_dirty(gui::Rect& r) override;
    void on_content_mouse(MouseKind kind, int64_t x, int64_t y, uint8_t buttons) override;
    void on_wheel(int steps, int64_t x, int64_t y) override;
    void on_resized() override { redraw(); }
private:
    void redraw();
    int tab_ = 0;                 // 0 — програми, 1 — усі потоки
    int sort_ = 1;                // 0 — за назвою, 1 — за процесором, 2 — за пам'яттю, 3 — за ID
    bool desc_ = true;
    uint32_t selected_ = 0;       // id потоку
    int top_ = 0;
    char message_[64] = {};
};

void start_desktop(Framebuffer* screen);  // створити робочий стіл і вікна
SysMonWindow* sysmon();
bool storage_eject(const char* mount);   // "usb0p1", "usb0", "sd0p1": безпечно вийняти носій
const char* config_dir();                 // "/hd0p2/zoria" або "" (немає диска, куди писати)

} // namespace apps
