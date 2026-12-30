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

namespace sched { void yield(); }

// Замок, що чекає, віддаючи процесор іншим (переривання не вимикає): для довгих операцій
// з пристроєм, коли потрібен таймер (очікування з тайм-аутом).
class Mutex {
public:
    void lock() { while (__atomic_exchange_n(&locked_, true, __ATOMIC_ACQUIRE)) sched::yield(); }
    void unlock() { __atomic_store_n(&locked_, false, __ATOMIC_RELEASE); }
private:
    bool locked_ = false;
};

class MutexGuard {
public:
    explicit MutexGuard(Mutex& m) : m_(m) { m_.lock(); }
    ~MutexGuard() { m_.unlock(); }
    MutexGuard(const MutexGuard&) = delete;
    MutexGuard& operator=(const MutexGuard&) = delete;
private:
    Mutex& m_;
};
