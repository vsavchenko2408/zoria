// Текстова консоль поверх framebuffer. Друкує одночасно на екран і в COM1.
// Тримає копію всього тексту в пам'яті (сітка клітинок), щоб прокрутка лише
// ПИСАЛА у відеопам'ять: читати з неї на справжньому залізі дуже повільно.
#pragma once
#include "framebuffer.hpp"

class Console {
public:
    void init(Framebuffer* fb, uint64_t top_px, unsigned scale);
    void resize();   // поверхня змінила розмір: зберегти текст, підлаштувати сітку

    void set_color(Color fg) { fg_ = fg; }
    void set_bg(Color bg) { cbg_ = bg; }   // тло наступних літер (таблиці); reset_bg — звичайне
    void reset_bg() { cbg_ = bg_; }
    uint64_t columns() const { return cols_; }
    void clear();
    void backspace();
    void show_cursor(bool visible);

    // Історія прокрутки (для вікон терміналу): рядки, що пішли за верхній край.
    void enable_history();
    void scroll_view(int lines);           // >0 — назад в історію, <0 — до свіжого тексту
    bool viewing_history() const { return view_ > 0; }

    // Яку частину своєї поверхні консоль змінила з минулого разу (для композитора).
    bool take_dirty(uint64_t& x, uint64_t& y, uint64_t& w, uint64_t& h);
    // Викликається, коли треба негайно показати текст (наприклад, при kernel panic).
    void (*flush_hook)() = nullptr;
    void flush() { if (flush_hook) flush_hook(); }

    Console& print(const char* s);
    Console& print(char c);
    Console& dec(uint64_t value, unsigned min_digits = 0);
    Console& hex(uint64_t value, unsigned digits = 0); // digits=0 — без ведучих нулів

private:
    struct Cell {
        char ch;
        Color fg;
        Color bg;
    };
    static constexpr uint64_t kMaxCols = 240, kMaxRows = 100;

    static constexpr uint64_t kHistory = 500;
    void newline();
    void back_to_live();                   // будь-який новий текст повертає до низу
    const Cell* view_line(uint64_t row) const;
    void mark(uint64_t x, uint64_t y, uint64_t w, uint64_t h);
    void draw_cell(uint64_t col, uint64_t row);
    void redraw_all();
    uint64_t line_height() const { return 10 * scale_; } // 8 пікселів літера + 2 проміжок

    Framebuffer* fb_ = nullptr;
    Cell cells_[kMaxRows][kMaxCols]{};
    uint64_t top_ = 0, cols_ = 0, rows_ = 0;
    uint64_t col_ = 0, row_ = 0;
    unsigned scale_ = 1;
    Color fg_{220, 220, 220};
    Color bg_{16, 18, 28};
    Color cbg_{16, 18, 28};                // тло, яким друкуємо зараз
    uint32_t utf8_cp_ = 0;                 // UTF-8: символ, що збирається з кількох байтів
    int utf8_need_ = 0;
    Cell* hist_ = nullptr;                 // kHistory x kMaxCols, кільце
    uint64_t hist_count_ = 0, hist_next_ = 0, view_ = 0;
    bool dirty_ = false;
    uint64_t dx0_ = 0, dy0_ = 0, dx1_ = 0, dy1_ = 0;
};

// Консолей може бути кілька: у кожного вікна терміналу своя. "console" — консоль
// поточного потоку (його терміналу), а для потоків без терміналу — системний журнал
// (до появи робочого столу журнал видно на екрані, потім він пишеться "за кадром").
extern Console g_log_console;
Console& current_console();
Console* panic_console(Framebuffer* screen);   // повноекранна консоль для kernel panic
#define console (current_console())
