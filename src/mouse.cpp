#include "mouse.hpp"
#include "io.hpp"
#include "power.hpp"
#include "lock.hpp"

namespace mouse {

namespace {

constexpr uint16_t DATA = 0x60, STATUS = 0x64, COMMAND = 0x64;

bool wait_write() { // можна писати, коли вхідний буфер контролера порожній
    for (int i = 0; i < 100000; ++i) if (!(io::inb(STATUS) & 0x02)) return true;
    return false;
}
bool wait_read() {  // можна читати, коли у вихідному буфері є байт
    for (int i = 0; i < 100000; ++i) if (io::inb(STATUS) & 0x01) return true;
    return false;
}

void controller_cmd(uint8_t cmd) { wait_write(); io::outb(COMMAND, cmd); }

// Байт для МИШІ (а не клавіатури) треба передати через команду 0xD4.
bool mouse_cmd(uint8_t cmd) {
    controller_cmd(0xD4);
    wait_write();
    io::outb(DATA, cmd);
    return wait_read() && io::inb(DATA) == 0xFA; // 0xFA = ACK
}

// Черга подій: переривання пише, головний цикл читає.
constexpr unsigned kQueue = 128;
Event g_queue[kQueue];
volatile unsigned g_head = 0, g_tail = 0;

uint8_t g_packet[4];
unsigned g_packet_size = 3;
uint8_t g_ps2_buttons = 0, g_usb_buttons = 0;   // кнопки тачпада і USB-миші натискають разом

void push(int dx, int dy, uint8_t buttons, int wheel) {
    const unsigned next = (g_head + 1) % kQueue;
    if (next == g_tail) return;
    g_queue[g_head] = {dx, dy, buttons, wheel};
    g_head = next;
}
unsigned g_index = 0;

} // namespace

bool init_locked();

bool init() {
    // Без переривань: інакше обробник IRQ12 забере відповіді миші (0xFA) на наші команди
    // (так було після сну — при старті переривання ще вимкнені).
    uint64_t flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    g_index = 0;
    const bool ok = init_locked();
    if (flags & 0x200) asm volatile("sti");
    return ok;
}

bool init_locked() {
    controller_cmd(0xA8);                 // увімкнути другий (aux) порт контролера

    controller_cmd(0x20);                 // прочитати байт конфігурації
    if (!wait_read()) return false;
    uint8_t config = io::inb(DATA);
    config |= 0x02;                       // дозволити IRQ12
    config &= ~0x20;                      // увімкнути тактування aux-порту
    controller_cmd(0x60);
    wait_write();
    io::outb(DATA, config);

    bool ok = mouse_cmd(0xF6);            // налаштування за замовчуванням
    // "Чарівна" послідовність IntelliMouse: частота 200, 100, 80, потім спитати ID.
    // Відповідь 3 — миша з колесом, пакети стають 4-байтовими.
    if (ok && mouse_cmd(0xF3) && mouse_cmd(200) && mouse_cmd(0xF3) && mouse_cmd(100)
           && mouse_cmd(0xF3) && mouse_cmd(80) && mouse_cmd(0xF2)) {
        if (wait_read()) {
            const uint8_t id = io::inb(DATA);
            if (id == 3 || id == 4) g_packet_size = 4;
        }
    }
    mouse_cmd(0xF3); mouse_cmd(100);      // звичайна частота
    ok = ok && mouse_cmd(0xF4);           // почати надсилати пакети
    while (io::inb(STATUS) & 0x01) io::inb(DATA); // прибрати залишки
    return ok;
}

void on_irq() {
    const uint8_t status = io::inb(STATUS);
    if (!(status & 0x01)) return;
    const uint8_t b = io::inb(DATA);
    power::note_input();

    // Синхронізація: у першому байті пакета біт 3 завжди 1.
    if (g_index == 0 && !(b & 0x08)) return;
    g_packet[g_index++] = b;
    if (g_index < g_packet_size) return;
    g_index = 0;

    const uint8_t flags = g_packet[0];
    if (flags & 0xC0) return;             // переповнення — пакет ненадійний

    // 9-бітні числа зі знаком: старший біт — у першому байті.
    int dx = int(g_packet[1]) - ((flags << 4) & 0x100);
    int dy = int(g_packet[2]) - ((flags << 3) & 0x100);

    // Просте прискорення: швидкий рух — далі.
    auto accel = [](int v) { return (v > 4 || v < -4) ? v * 2 : v; };

    g_ps2_buttons = flags & 0x07;
    int wheel = 0;
    if (g_packet_size == 4) wheel = -int(int8_t(uint8_t(g_packet[3] << 4)) >> 4);   // 4 біти зі знаком, + — до себе
    push(accel(dx), -accel(dy), uint8_t(g_ps2_buttons | g_usb_buttons), wheel);
}

bool ps2_has_wheel() { return g_packet_size == 4; }

void push_usb(int dx, int dy, uint8_t buttons, int wheel) {
    // Прискорення м'якше, ніж у тачпада: USB-миша й так дає точні зсуви.
    auto accel = [](int v) { return (v > 6 || v < -6) ? v * 2 : v; };
    {
        IrqGuard guard;                // черга спільна з перериванням IRQ12
        g_usb_buttons = buttons & 0x07;
        push(accel(dx), accel(dy), uint8_t(g_ps2_buttons | g_usb_buttons), wheel);
    }
    power::note_input();
}


bool get_event(Event& e) {
    if (g_tail == g_head) return false;
    e = g_queue[g_tail];
    g_tail = (g_tail + 1) % kQueue;
    return true;
}

} // namespace mouse
