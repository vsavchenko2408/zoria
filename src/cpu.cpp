#include "cpu.hpp"
#include "gm45.hpp"
#include "console.hpp"
#include "gui.hpp"
#include "pic.hpp"
#include "timer.hpp"
#include "keyboard.hpp"
#include "mouse.hpp"
#include "scheduler.hpp"
#include "syscall.hpp"
#include "io.hpp"
#include "smp.hpp"
#include "lock.hpp"

namespace {

// ---- GDT -------------------------------------------------------------------
// У 64-бітному режимі сегменти майже не використовуються, але таблиця потрібна:
// процесор бере з неї рівень привілеїв коду (ядро = кільце 0).
// Таблиця НЕ const: процесор сам записує в дескриптор біт "accessed" під час
// завантаження сегмента. Якщо таблиця в пам'яті лише для читання — page fault.
uint64_t gdt[] = {
    0x0000000000000000, // 0x00: нульовий дескриптор (обов'язковий)
    0x00AF9B000000FFFF, // 0x08: код ядра, 64-біт, кільце 0
    0x00CF93000000FFFF, // 0x10: дані ядра
    0x00CFF3000000FFFF, // 0x18: дані користувача, кільце 3 (селектор 0x1B)
    0x00AFFB000000FFFF, // 0x20: код користувача, 64-біт, кільце 3 (селектор 0x23)
    0, 0,               // 0x28: TSS ядра 0 (16 байтів, заповнюємо під час старту)
    0, 0,               // 0x38: TSS ядра 1
    0, 0,               // 0x48: TSS ядра 2
    0, 0,               // 0x58: TSS ядра 3
};

// TSS у 64-бітному режимі потрібен для одного: коли програма (кільце 3) отримує
// переривання, процесор бере звідси rsp0 — стек ядра, на який треба перейти.
struct [[gnu::packed]] Tss {
    uint32_t reserved0;
    uint64_t rsp0, rsp1, rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
};
static_assert(sizeof(Tss) == 104);
Tss tss[4];                 // свій для кожного ядра: у кожного свій стек ядра для переривань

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

extern "C" uint64_t isr_stub_table[51];
extern "C" void isr_syscall();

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
    console.print("\n[!] ").print((f->cs & 3) ? "Program '" : "Thread '").print(t->name).print("' crashed: ").print(kExceptionNames[f->vector]);
    if (f->vector == 14) console.print(" at ").hex(cpu::read_cr2(), 16);
    console.print("\n    RIP=").hex(f->rip, 16).print(". The thread was stopped, the system keeps running.\n");
    console.set_color({220, 220, 220});
    if (t->on_crash) t->on_crash();
    sched::exit();
}

[[noreturn]] void panic(const InterruptFrame* f) {
    if (sched::running() && !sched::current()->critical) kill_faulting_thread(f);
    // Kernel panic видно завжди: друкуємо прямо на екран, поверх робочого столу.
    gpu::show_primary();                     // подвійний буфер: показати основний кадр, у який друкуємо
    if (sched::running())
        if (Console* pc = panic_console(gui::desktop.screen())) sched::current()->con = pc;

    console.set_color({255, 90, 90});
    console.print("\n\n*** KERNEL PANIC: ").print(kExceptionNames[f->vector])
           .print(" (exception ").dec(f->vector).print(") ***\n");
    console.set_color({255, 200, 200});
    console.print("RIP=").hex(f->rip, 16).print("  error=").hex(f->error_code).print('\n');
    if (f->vector == 14) console.print("CR2 (bad address)=").hex(cpu::read_cr2(), 16).print('\n');
    console.print("RSP=").hex(f->rsp, 16).print("  RAX=").hex(f->rax, 16).print('\n');
    if (sched::running()) console.print("Thread: ").print(sched::current()->name);
    console.print("  core ").dec(uint64_t(smp::cpu() + 1)).print('\n');
    // Верхівка стеку: після call за нульовою адресою там адреса того, хто викликав.
    if (f->rsp >= 0xFFFF800000000000ull && (f->rsp & 7) == 0) {
        const auto* st = reinterpret_cast<const uint64_t*>(f->rsp);
        console.print("Stack:");
        for (int i = 0; i < 6; ++i) {
            if (((f->rsp + uint64_t(i) * 8) & 0xFFF) == 0 && i) break;   // не виходити за сторінку
            console.print(' ').hex(st[i], 16);
            if (i == 2) console.print("\n      ");
        }
        console.print('\n');
    }
    console.print("System halted. Restart the computer.\n");
    console.flush(); // показати повідомлення, навіть якщо працює віконна система
    io::halt_forever();
}

} // namespace

// Сюди приходять ВСІ переривання з isr.asm.
extern "C" void interrupt_dispatch(InterruptFrame* frame) {
    const uint64_t v = frame->vector;

    if (v == 0x80) {          // системний виклик з програми (сам бере замок, коли треба)
        syscall::dispatch(frame);
        return;
    }
    IrqGuard guard;           // на двох ядрах — великий замок ядра
    if (v < 32) {             // виняток процесора — помилка в ядрі або в програмі
        if (smp::cpu() != 0 && sched::running() && sched::current()->in_user) sched::to_first_core();   // розбиратися — на першому ядрі
        panic(frame);
    }
    if (v == 48) {            // таймер другого ядра
        smp::lapic_eoi();
        smp::ap_tick();
        return;
    }
    if (v == 49) return;      // "фантомне" переривання APIC — нічого не робити
    if (v == 50) {            // інше ядро просить переглянути, кому працювати
        smp::lapic_eoi();
        sched::kicked();
        return;
    }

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
        default: pic::call(irq); break;   // наприклад, SCI від ACPI
    }
    pic::end_of_interrupt(irq);
}

namespace cpu {

void load_gdt_for(int index) {
    // Дескриптор TSS: база й межа розкидані по двох 8-байтових словах.
    const uint64_t base = reinterpret_cast<uint64_t>(&tss[index]);
    const uint64_t limit = sizeof(Tss) - 1;
    tss[index].iomap_base = sizeof(Tss);
    gdt[5 + index * 2] = (limit & 0xFFFF) | ((base & 0xFFFFFF) << 16) | (0x89ull << 40)   // 0x89: присутній, 64-бітний TSS
                       | (((limit >> 16) & 0xF) << 48) | (((base >> 24) & 0xFF) << 56);
    gdt[6 + index * 2] = base >> 32;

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
    asm volatile("ltr %w0" : : "r"(uint16_t(0x28 + index * 16)));   // завантажити TSS цього ядра
}

void load_gdt() { load_gdt_for(0); }

void set_kernel_stack(uint64_t top) { tss[smp::cpu()].rsp0 = top; }

void load_idt_only() {
    static const TablePointer idtr{sizeof(idt) - 1, reinterpret_cast<uint64_t>(idt)};
    asm volatile("lidt %0" : : "m"(idtr) : "memory");
}

void load_idt() {
    for (int i = 0; i < 51; ++i) {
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
    // int 0x80 — системні виклики. DPL=3 (0xEE): викликати можна з кільця 3.
    const uint64_t sc = reinterpret_cast<uint64_t>(isr_syscall);
    idt[0x80] = {static_cast<uint16_t>(sc), 0x08, 0, 0xEE, static_cast<uint16_t>(sc >> 16),
                 static_cast<uint32_t>(sc >> 32), 0};
    static const TablePointer idtr{sizeof(idt) - 1, reinterpret_cast<uint64_t>(idt)};
    asm volatile("lidt %0" : : "m"(idtr) : "memory");
}

// FPU/SSE: самому ядру вони не потрібні (зібране з -mno-sse), але програмам — так.
// CR0: EM=0 (не емулювати), MP=1, NE=1 (помилки — винятком #MF), TS=0.
// CR4: OSFXSR=1 (ОС зберігає стан через FXSAVE), OSXMMEXCPT=1 (винятки SSE — #XM).
void enable_fpu() {
    uint64_t cr0, cr4;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~((1ull << 2) | (1ull << 3));
    cr0 |= (1ull << 1) | (1ull << 5);
    asm volatile("mov %0, %%cr0" : : "r"(cr0));
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ull << 9) | (1ull << 10);
    asm volatile("mov %0, %%cr4" : : "r"(cr4));
    asm volatile("fninit");
}

} // namespace cpu
