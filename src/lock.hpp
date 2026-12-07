// Захист спільних даних. У нас один процесор, тож щоб інший потік не втрутився
// посеред операції, досить тимчасово вимкнути переривання (тоді таймер не
// перемкне задачу). RAII: увімкнення відновиться автоматично в деструкторі.
#pragma once
#include <stdint.h>

class IrqGuard {
public:
    IrqGuard() { asm volatile("pushfq; popq %0; cli" : "=r"(flags_) : : "memory"); }
    ~IrqGuard() { if (flags_ & (1u << 9)) asm volatile("sti" : : : "memory"); }
    IrqGuard(const IrqGuard&) = delete;
    IrqGuard& operator=(const IrqGuard&) = delete;
private:
    uint64_t flags_;
};
