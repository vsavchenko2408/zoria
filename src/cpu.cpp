#include "cpu.hpp"
#include "console.hpp"
#include "pic.hpp"
#include "timer.hpp"
#include "keyboard.hpp"
#include "mouse.hpp"
#include "scheduler.hpp"
#include "io.hpp"

namespace {

// ---- GDT -------------------------------------------------------------------
// У 64-бітному режимі сегменти майже не використовуються, але таблиця потрібна:
// процесор бере з неї рівень привілеїв коду (ядро = кільце 0).
// Таблиця НЕ const: процесор сам записує в дескриптор біт "accessed" під час
// завантаження сегмента. Якщо таблиця в пам'яті лише для читання — page fault.
uint64_t gdt[] = {
    0x0000000000000000, // 0x00: нульовий дескриптор (обов'язковий)
    0x00AF9B000000FFFF, // 0x08: код ядра, 64-біт
    0x00CF93000000FFFF, // 0x10: дані ядра
};

struct [[gnu::packed]] TablePointer {
    uint16_t limit;
    uint64_t base;
};

// ---- IDT -------------------------------------------------------------------
struct [[gnu::packed]] IdtEntry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;   // 0x8E = присутній, кільце 0, interrupt gate
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
};

IdtEntry idt[256];

extern "C" uint64_t isr_stub_table[48];

const char* const kExceptionNames[32] = {
    "Division by zero", "Debug", "NMI", "Breakpoint", "Overflow", "Bound range",
    "Invalid opcode", "Device not available", "Double fault", "Coprocessor overrun",
    "Invalid TSS", "Segment not present", "Stack fault", "General protection fault",
    "Page fault", "Reserved", "x87 FPU error", "Alignment check", "Machine check",
    "SIMD error", "Virtualization", "Control protection", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved", "Hypervisor injection",
    "VMM communication", "Security", "Reserved",
};

// Виняток у звичайному (не критичному) потоці: вбиваємо тільки цей потік,
// решта системи працює далі.
[[noreturn]] void kill_faulting_thread(const InterruptFrame* f) {
    sched::Thread* t = sched::current();
    console.set_color({255, 120, 90});
    console.print("\n[!] Thread '").print(t->name).print("' crashed: ").print(kExceptionNames[f->vector]);
    if (f->vector == 14) console.print(" at ").hex(cpu::read_cr2(), 16);
    console.print("\n    RIP=").hex(f->rip, 16).print(". The thread was stopped, the system keeps running.\n");
    console.set_color({220, 220, 220});
    if (t->on_crash) t->on_crash();
    sched::exit();
}

[[noreturn]] void panic(const InterruptFrame* f) {
    if (sched::running() && !sched::current()->critical) kill_faulting_thread(f);

    console.set_color({255, 90, 90});
    console.print("\n\n*** KERNEL PANIC: ").print(kExceptionNames[f->vector])
           .print(" (exception ").dec(f->vector).print(") ***\n");
    console.set_color({255, 200, 200});
    console.print("RIP=").hex(f->rip, 16).print("  error=").hex(f->error_code).print('\n');
    if (f->vector == 14) console.print("CR2 (bad address)=").hex(cpu::read_cr2(), 16).print('\n');
    console.print("RSP=").hex(f->rsp, 16).print("  RAX=").hex(f->rax, 16).print('\n');
    if (sched::running()) console.print("Thread: ").print(sched::current()->name).print('\n');
    console.print("System halted. Restart the computer.\n");
    console.flush(); // показати повідомлення, навіть якщо працює віконна система
    io::halt_forever();
}

} // namespace

// Сюди приходять ВСІ переривання з isr.asm.
extern "C" void interrupt_dispatch(InterruptFrame* frame) {
    const uint64_t v = frame->vector;

    if (v < 32) panic(frame); // виняток процесора — помилка в ядрі

    const uint8_t irq = static_cast<uint8_t>(v - pic::kIrqBase);
    if (pic::is_spurious(irq)) return;

    if (irq == 0) {
        // EOI надсилаємо ДО перемикання: інакше PIC не дасть наступного тику,
        // поки цей потік не отримає процесор знову.
        pic::end_of_interrupt(irq);
        timer::on_tick();
        sched::on_tick();   // тут може статися перемикання на інший потік
        return;
    }
    switch (irq) {
        case 1: keyboard::on_irq(); break;
        case 12: mouse::on_irq(); break;
        default: break;
    }
    pic::end_of_interrupt(irq);
}

namespace cpu {

void load_gdt() {
    static const TablePointer gdtr{sizeof(gdt) - 1, reinterpret_cast<uint64_t>(gdt)};
    asm volatile(
        "lgdt %0\n"
        // CS не можна змінити простим mov — робимо "далекий повернення".
        "pushq $0x08\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
        "mov $0x10, %%ax\n"
        "mov %%ax, %%ds\n"
        "mov %%ax, %%es\n"
        "mov %%ax, %%ss\n"
        "mov %%ax, %%fs\n"
        "mov %%ax, %%gs\n"
        : : "m"(gdtr) : "rax", "memory");
}

void load_idt() {
    for (int i = 0; i < 48; ++i) {
        const uint64_t addr = isr_stub_table[i];
        idt[i] = {
            .offset_low = static_cast<uint16_t>(addr),
            .selector = 0x08,
            .ist = 0,
            .type_attr = 0x8E,
            .offset_mid = static_cast<uint16_t>(addr >> 16),
            .offset_high = static_cast<uint32_t>(addr >> 32),
            .reserved = 0,
        };
    }
    static const TablePointer idtr{sizeof(idt) - 1, reinterpret_cast<uint64_t>(idt)};
    asm volatile("lidt %0" : : "m"(idtr) : "memory");
}

} // namespace cpu
