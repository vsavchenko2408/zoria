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
void load_idt();

inline void enable_interrupts()  { asm volatile("sti"); }
inline void disable_interrupts() { asm volatile("cli"); }

inline uint64_t read_cr2() {
    uint64_t v;
    asm volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

} // namespace cpu
