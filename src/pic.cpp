#include "pic.hpp"
#include "io.hpp"

namespace pic {

namespace {
constexpr uint16_t MASTER_CMD = 0x20, MASTER_DATA = 0x21;
constexpr uint16_t SLAVE_CMD  = 0xA0, SLAVE_DATA  = 0xA1;

void io_wait() { io::outb(0x80, 0); } // коротка пауза для старого заліза

uint8_t read_isr(uint16_t cmd_port) {
    io::outb(cmd_port, 0x0B); // OCW3: прочитати регістр "в обслуговуванні"
    return io::inb(cmd_port);
}
} // namespace

void init() {
    // ICW1: почати ініціалізацію, буде ICW4
    io::outb(MASTER_CMD, 0x11); io_wait();
    io::outb(SLAVE_CMD, 0x11);  io_wait();
    // ICW2: базові вектори
    io::outb(MASTER_DATA, kIrqBase);     io_wait();
    io::outb(SLAVE_DATA, kIrqBase + 8);  io_wait();
    // ICW3: slave підключений до IRQ2 master'а
    io::outb(MASTER_DATA, 0x04); io_wait();
    io::outb(SLAVE_DATA, 0x02);  io_wait();
    // ICW4: режим 8086
    io::outb(MASTER_DATA, 0x01); io_wait();
    io::outb(SLAVE_DATA, 0x01);  io_wait();
    // Замаскувати все, крім каскаду IRQ2
    io::outb(MASTER_DATA, 0xFB);
    io::outb(SLAVE_DATA, 0xFF);
}

void unmask(uint8_t irq) {
    const uint16_t port = irq < 8 ? MASTER_DATA : SLAVE_DATA;
    const uint8_t bit = irq < 8 ? irq : irq - 8;
    io::outb(port, io::inb(port) & ~(1u << bit));
}

void end_of_interrupt(uint8_t irq) {
    if (irq >= 8) io::outb(SLAVE_CMD, 0x20);
    io::outb(MASTER_CMD, 0x20);
}

bool is_spurious(uint8_t irq) {
    if (irq == 7 && !(read_isr(MASTER_CMD) & 0x80)) return true;
    if (irq == 15 && !(read_isr(SLAVE_CMD) & 0x80)) {
        io::outb(MASTER_CMD, 0x20); // master все одно чекає EOI
        return true;
    }
    return false;
}

namespace {
Handler g_handlers[16] = {};
void* g_ctx[16] = {};
} // namespace

bool install(uint8_t irq, Handler fn, void* ctx) {
    if (irq >= 16 || g_handlers[irq]) return false;
    g_ctx[irq] = ctx;
    g_handlers[irq] = fn;
    unmask(irq);
    return true;
}

void uninstall(uint8_t irq) {
    if (irq < 16) g_handlers[irq] = nullptr;
}

bool call(uint8_t irq) {
    return irq < 16 && g_handlers[irq] && g_handlers[irq](g_ctx[irq]);
}

} // namespace pic
