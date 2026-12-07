#include "keyboard.hpp"
#include "io.hpp"
#include "power.hpp"

namespace keyboard {

namespace {

constexpr uint16_t DATA = 0x60, STATUS = 0x64;

// Набір скан-кодів 1 (контролер PS/2 перекладає в нього за замовчуванням).
// Індекс — скан-код натискання, значення — символ. Розкладка поки US.
constexpr char kNormal[128] = {
    0, 27, '1','2','3','4','5','6','7','8','9','0','-','=', '\b',
    '\t','q','w','e','r','t','y','u','i','o','p','[',']','\n',
    0, 'a','s','d','f','g','h','j','k','l',';','\'','`',
    0, '\\','z','x','c','v','b','n','m',',','.','/', 0,
    '*', 0, ' ',
};
constexpr char kShift[128] = {
    0, 27, '!','@','#','$','%','^','&','*','(',')','_','+', '\b',
    '\t','Q','W','E','R','T','Y','U','I','O','P','{','}','\n',
    0, 'A','S','D','F','G','H','J','K','L',':','"','~',
    0, '|','Z','X','C','V','B','N','M','<','>','?', 0,
    '*', 0, ' ',
};

constexpr uint8_t SC_LSHIFT = 0x2A, SC_RSHIFT = 0x36, SC_CAPS = 0x3A, SC_CTRL = 0x1D;

// Кільцевий буфер: переривання пише, головний цикл читає.
constexpr unsigned kBufSize = 64;
volatile int g_buf[kBufSize];
volatile unsigned g_head = 0, g_tail = 0;

bool g_shift = false, g_caps = false, g_ctrl = false, g_extended = false;
volatile bool g_interrupt = false;

void push(int c) {
    const unsigned next = (g_head + 1) % kBufSize;
    if (next == g_tail) return; // буфер повний — символ втрачаємо
    g_buf[g_head] = c;
    g_head = next;
}

bool is_letter(char c) { return c >= 'a' && c <= 'z'; }

} // namespace

void init() {
    // Вичитати все, що могло накопичитись до нас (наприклад, від BIOS).
    for (int i = 0; i < 32 && (io::inb(STATUS) & 1); ++i) io::inb(DATA);
}

void on_irq() {
    const uint8_t sc = io::inb(DATA);
    power::note_input();

    if (sc == 0xE0) { g_extended = true; return; } // префікс розширеної клавіші

    const bool released = sc & 0x80;
    const uint8_t code = sc & 0x7F;

    if (g_extended) {
        g_extended = false;
        if (released) return;
        switch (code) {
            case 0x48: push(KeyUp); break;
            case 0x50: push(KeyDown); break;
            case 0x4B: push(KeyLeft); break;
            case 0x4D: push(KeyRight); break;
            case SC_CTRL: g_ctrl = true; break;
            default: break;
        }
        return;
    }

    if (code == SC_LSHIFT || code == SC_RSHIFT) { g_shift = !released; return; }
    if (code == SC_CTRL) { g_ctrl = !released; return; }
    if (released) return;
    if (code == SC_CAPS) { g_caps = !g_caps; return; }

    char c = g_shift ? kShift[code] : kNormal[code];
    if (!c) return;
    if (g_caps && is_letter(kNormal[code])) c = g_shift ? kNormal[code] : kShift[code];
    if (g_ctrl && is_letter(kNormal[code])) c = static_cast<char>(kNormal[code] - 'a' + 1); // Ctrl+A = 1 ...
    if (c == 3) { g_interrupt = true; return; }   // Ctrl+C — сигнал "зупинити програму", не символ
    push(c);
}

bool take_interrupt() {
    const bool v = g_interrupt;
    g_interrupt = false;
    return v;
}

int get_char() {
    if (g_tail == g_head) return -1;
    const int c = g_buf[g_tail];
    g_tail = (g_tail + 1) % kBufSize;
    return c;
}

} // namespace keyboard
