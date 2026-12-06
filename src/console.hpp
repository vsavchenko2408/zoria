// Текстова консоль поверх framebuffer. Друкує одночасно на екран і в COM1.
#pragma once
#include "framebuffer.hpp"

class Console {
public:
    // Консоль займає область екрана починаючи з top_px.
    void init(Framebuffer* fb, uint64_t top_px, unsigned scale);

    void set_color(Color fg) { fg_ = fg; }

    Console& print(const char* s);
    Console& print(char c);
    Console& dec(uint64_t value);
    Console& hex(uint64_t value, unsigned digits = 0); // digits=0 — без ведучих нулів

private:
    void newline();

    Framebuffer* fb_ = nullptr;
    uint64_t top_ = 0, cols_ = 0, rows_ = 0;
    uint64_t col_ = 0, row_ = 0;
    unsigned scale_ = 1;
    Color fg_{220, 220, 220};
    Color bg_{16, 18, 28};
};

extern Console console;
