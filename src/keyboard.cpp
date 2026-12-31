#include "keyboard.hpp"
#include "io.hpp"
#include "timer.hpp"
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

// Українська розкладка (стандартна, як у Windows "Українська (розширена)"): для кожного
// скан-коду — мала літера (Unicode); 0 — як у US.
constexpr uint16_t kUkr[128] = {
    // 0x00..0x0F: цифри — як у US (окремі символи з Shift — нижче)
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    // 0x10 q w e r t y u i o p [ ]
    0x439,0x446,0x443,0x43A,0x435,0x43D,0x433,0x448,0x449,0x437,0x445,0x457, 0,0,
    // 0x1E a s d f g h j k l ; ' `
    0x444,0x456,0x432,0x430,0x43F,0x440,0x43E,0x43B,0x434,0x436,0x454,'\'' ,
    0, 0x491,          // 0x2A Shift, 0x2B \ -> ґ
    // 0x2C z x c v b n m , . /
    0x44F,0x447,0x441,0x43C,0x438,0x442,0x44C,0x431,0x44E,'.',
};

int g_layout = 0;

int upper_cyr(int c) {
    if (c >= 0x430 && c <= 0x44F) return c - 0x20;
    switch (c) { case 0x456: return 0x406; case 0x457: return 0x407; case 0x454: return 0x404; case 0x491: return 0x490; }
    return c;
}

constexpr uint8_t SC_LSHIFT = 0x2A, SC_RSHIFT = 0x36, SC_CAPS = 0x3A, SC_CTRL = 0x1D, SC_ALT = 0x38;

// Кільцевий буфер: переривання пише, головний цикл читає.
constexpr unsigned kBufSize = 64;
volatile int g_buf[kBufSize];
volatile unsigned g_head = 0, g_tail = 0;

bool g_shift = false, g_caps = false, g_ctrl = false, g_alt = false, g_extended = false, g_win = false;
int g_switch = 0;                      // яка комбінація міняє розкладку (SwitchMode)
int g_delay = 1, g_rate = 1;           // автоповтор: затримка 0..3 (250..1000 мс), швидкість 0 повільно .. 2 швидко
uint64_t g_ignore_until = 0;
bool g_combo_used = false;   // у цьому натисканні Alt+Shift уже перемкнули розкладку
volatile bool g_interrupt = false;
volatile int g_hotkey = 0;      // клавіша знімка екрана (take_hotkey)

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

// Після сну контролер клавіатури (i8042) скинуто: знову ввімкнути переклад кодів (набір 2 -> 1),
// переривання IRQ1 і такт клавіатури, а саму клавіатуру — розбудити.
void ignore_for_a_moment() { g_ignore_until = timer::ticks() + timer::kHz / 3; }

void reinit_locked();

void reinit() {
    uint64_t flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");   // відповідь 0xFA — нам, а не обробнику IRQ1
    reinit_locked();
    if (flags & 0x200) asm volatile("sti");
}

void apply_typematic();

void reinit_locked() {
    auto wait_write = [] { for (int i = 0; i < 100000 && (io::inb(STATUS) & 2); ++i) {} };
    auto wait_read = [] { for (int i = 0; i < 100000; ++i) if (io::inb(STATUS) & 1) return true; return false; };
    for (int i = 0; i < 32 && (io::inb(STATUS) & 1); ++i) io::inb(DATA);
    wait_write(); io::outb(STATUS, 0xAE);              // увімкнути порт клавіатури
    wait_write(); io::outb(STATUS, 0x20);              // прочитати конфігурацію
    uint8_t cfg = wait_read() ? io::inb(DATA) : 0x45;
    cfg |= 0x01 | 0x40;                                // IRQ1 і переклад
    cfg &= ~0x10;                                      // такт клавіатури
    wait_write(); io::outb(STATUS, 0x60);
    wait_write(); io::outb(DATA, cfg);
    wait_write(); io::outb(DATA, 0xF4);                // клавіатурі: надсилати натискання
    if (wait_read()) io::inb(DATA);                    // 0xFA
    g_extended = false; g_shift = false; g_ctrl = false; g_alt = false; g_win = false;
    if (g_delay != 1 || g_rate != 1) apply_typematic();       // свій автоповтор — і після сну
    g_ignore_until = timer::ticks() + timer::kHz / 3;  // залишки від пробудження — не літери
}

// Комбінація зміни розкладки: спрацьовує, щойно натиснуто обидві клавіші.
void combo_check(bool released) {
    if (released) { g_combo_used = false; return; }
    const bool hit = (g_switch == SwitchAltShift && g_alt && g_shift) || (g_switch == SwitchCtrlShift && g_ctrl && g_shift);
    if (hit && !g_combo_used) { toggle_layout(); g_combo_used = true; }
}

void on_irq() {
    const uint8_t st = io::inb(STATUS);
    const uint8_t sc = io::inb(DATA);
    if (st & 0x20) return;                             // байт від миші (напр. її код 0x03 = клавіша "2"), не від клавіатури
    if (timer::ticks() < g_ignore_until) return;
    power::note_input();

    if (sc == 0xE0) { g_extended = true; return; } // префікс розширеної клавіші

    const bool released = sc & 0x80;
    const uint8_t code = sc & 0x7F;

    if (g_extended) {
        g_extended = false;
        if (code == SC_CTRL) { g_ctrl = !released; combo_check(released); return; }   // правий Ctrl
        if (code == SC_ALT) { g_alt = !released; combo_check(released); return; }     // правий Alt
        if (code == 0x5B || code == 0x5C) { g_win = !released; return; }               // клавіша Windows
        if (released) return;
        if (code == 0x37) { g_hotkey = g_shift ? 2 : 1; return; }     // Print Screen (Shift — область)
        switch (code) {
            case 0x48: push(KeyUp); break;
            case 0x50: push(KeyDown); break;
            case 0x4B: push(KeyLeft); break;
            case 0x4D: push(KeyRight); break;
            case 0x47: push(KeyHome); break;
            case 0x4F: push(KeyEnd); break;
            case 0x53: push(KeyDelete); break;
            case 0x49: push(KeyPageUp); break;
            case 0x51: push(KeyPageDown); break;
            default: break;
        }
        return;
    }

    if (code == SC_LSHIFT || code == SC_RSHIFT) { g_shift = !released; combo_check(released); return; }
    if (code == SC_CTRL) { g_ctrl = !released; combo_check(released); return; }
    if (code == SC_ALT) { g_alt = !released; combo_check(released); return; }
    if (released) return;
    if (code == SC_CAPS) {
        if (g_switch == SwitchCaps) { toggle_layout(); return; }   // Caps Lock міняє розкладку
        g_caps = !g_caps;
        return;
    }
    if (code == 0x39 && g_win && g_switch == SwitchWinSpace) { toggle_layout(); return; }   // Win+Space
    if (g_win && g_shift && code >= 0x04 && code <= 0x06) { g_hotkey = code - 0x03; return; }   // Win+Shift+3/4/5 (як у macOS)
    if (code >= 0x3B && code <= 0x44) { push(KeyF1 + (code - 0x3B)); return; }           // F1..F10
    if (code == 0x57 || code == 0x58) { push(KeyF1 + 10 + (code - 0x57)); return; }      // F11, F12

    if (g_ctrl && is_letter(kNormal[code])) {                 // Ctrl+літера — за латинською клавішею
        const char cc = static_cast<char>(kNormal[code] - 'a' + 1);
        if (cc == 3) g_interrupt = true;   // Ctrl+C: зупинити програму в терміналі, а вікнам — "копіювати"
        push(cc);
        return;
    }
    if (g_layout == 1 && !g_ctrl) {
        int u = code < 128 ? kUkr[code] : 0;
        if (u) {
            const bool letter = u >= 0x400;
            if (letter && (g_shift != g_caps)) u = upper_cyr(u);
            else if (!letter && g_shift) u = u == '.' ? ',' : u == '\'' ? 0x2BC : u;   // Shift+/ — кома
            push(u == 0x2BC ? '\'' : u);
            return;
        }
        if (g_shift) {                       // цифровий ряд: інші знаки, ніж у US
            switch (code) {
                case 0x03: push('"'); return;          // Shift+2
                case 0x04: push('#'); return;          // Shift+3 (№ у шрифті немає)
                case 0x05: push(';'); return;          // Shift+4
                case 0x07: push(':'); return;          // Shift+6
                case 0x08: push('?'); return;          // Shift+7
                default: break;
            }
        }
    }
    char c = g_shift ? kShift[code] : kNormal[code];
    if (!c) return;
    if (g_caps && is_letter(kNormal[code])) c = g_shift ? kNormal[code] : kShift[code];
    if (g_ctrl && is_letter(kNormal[code])) c = static_cast<char>(kNormal[code] - 'a' + 1); // Ctrl+A = 1 ...
    if (c == 3) g_interrupt = true;   // Ctrl+C — сигнал "зупинити програму" (і символ — для вікон)
    push(c);
}

int take_hotkey() {
    const int v = g_hotkey;
    g_hotkey = 0;
    return v;
}

bool take_interrupt() {
    const bool v = g_interrupt;
    g_interrupt = false;
    return v;
}

// Автоповтор клавіш (команда 0xF3 клавіатури PS/2): біти 5-6 — затримка, 0-4 — швидкість (0 — найшвидше).
void apply_typematic() {
    auto wait_write = [] { for (int i = 0; i < 100000 && (io::inb(STATUS) & 2); ++i) {} };
    auto wait_read = [] { for (int i = 0; i < 100000; ++i) if (io::inb(STATUS) & 1) return true; return false; };
    static const uint8_t rates[3] = {0x14, 0x0B, 0x04};          // ~10, ~16, ~21 повторів за секунду
    const uint8_t v = uint8_t((g_delay & 3) << 5 | rates[g_rate < 0 ? 0 : g_rate > 2 ? 2 : g_rate]);
    uint64_t flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    wait_write(); io::outb(DATA, 0xF3);
    if (wait_read()) io::inb(DATA);
    wait_write(); io::outb(DATA, v);
    if (wait_read()) io::inb(DATA);
    if (flags & 0x200) asm volatile("sti");
}

int layout() { return g_layout; }
int switch_mode() { return g_switch; }
void set_switch_mode(int m) { g_switch = m >= 0 && m < SwitchCount ? m : 0; }
int repeat_delay() { return g_delay; }
int repeat_rate() { return g_rate; }
void set_repeat(int delay, int rate) { g_delay = delay & 3; g_rate = rate < 0 ? 0 : rate > 2 ? 2 : rate; apply_typematic(); }
void set_layout(int l) { g_layout = l ? 1 : 0; }
void toggle_layout() { g_layout ^= 1; }

int utf8_encode(int cp, char out[4]) {
    if (cp < 0x80) { out[0] = char(cp); return 1; }
    if (cp < 0x800) { out[0] = char(0xC0 | (cp >> 6)); out[1] = char(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) { out[0] = char(0xE0 | (cp >> 12)); out[1] = char(0x80 | ((cp >> 6) & 0x3F)); out[2] = char(0x80 | (cp & 0x3F)); return 3; }
    out[0] = char(0xF0 | (cp >> 18)); out[1] = char(0x80 | ((cp >> 12) & 0x3F)); out[2] = char(0x80 | ((cp >> 6) & 0x3F)); out[3] = char(0x80 | (cp & 0x3F));
    return 4;
}

int get_char() {
    if (g_tail == g_head) return -1;
    const int c = g_buf[g_tail];
    g_tail = (g_tail + 1) % kBufSize;
    return c;
}

} // namespace keyboard
