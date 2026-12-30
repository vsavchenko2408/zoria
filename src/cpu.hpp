// Таблиці процесора: GDT (сегменти) та IDT (обробники переривань).
#pragma once
#include <stdint.h>

// Стан процесора в момент переривання — саме в такому порядку його кладе isr.asm.
struct InterruptFrame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error_code;
    uint64_t rip, cs, rflags, rsp, ss; // це кладе сам процесор
};

namespace cpu {

void load_gdt();
void load_gdt_for(int cpu_index);     // GDT і свій TSS для ядра cpu_index
void load_idt();
void load_idt_only();                 // лише lidt (таблицю вже заповнено) — для другого ядра
void set_kernel_stack(uint64_t top);
void enable_fpu();                     // дозволити FPU/SSE (для програм)   // TSS.rsp0: куди перейти зі стеку програми при перериванні

constexpr uint16_t kUserCode = 0x23, kUserData = 0x1B; // селектори кільця 3

inline void enable_interrupts()  { asm volatile("sti"); }
inline void disable_interrupts() { asm volatile("cli"); }

inline uint64_t read_cr2() {
    uint64_t v;
    asm volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

} // namespace cpu
