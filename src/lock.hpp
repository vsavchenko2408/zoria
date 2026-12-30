// Захист спільних даних. На одному ядрі досить тимчасово вимкнути переривання (тоді таймер
// не перемкне задачу); на двох — ще й узяти великий замок ядра. RAII: усе відновиться в деструкторі.
#pragma once
#include <stdint.h>

// Два ядра: "великий замок ядра". Хто в IrqGuard — той (і лише він) змінює спільні дані ядра;
// друге ядро в цей час працює з програмою або чекає біля замка. Поки ядро одне — замок не потрібен.
namespace smp {
extern volatile bool g_on;               // друге ядро запущене
int cpu();                               // номер поточного ядра (0 — головне)
}
struct BigLock {
    volatile uint32_t taken;
    volatile int owner;                  // номер ядра або -1
    int depth;                           // скільки IrqGuard вкладено (у власника)
};
extern BigLock g_big_lock;

inline bool big_lock_acquire() {
    if (!smp::g_on) return false;
    const int me = smp::cpu();
    if (g_big_lock.owner == me) { ++g_big_lock.depth; return true; }
    while (__atomic_exchange_n(&g_big_lock.taken, 1u, __ATOMIC_ACQUIRE))
        while (g_big_lock.taken) asm volatile("pause");
    g_big_lock.owner = me;
    g_big_lock.depth = 1;
    return true;
}
inline void big_lock_release() {
    if (--g_big_lock.depth > 0) return;
    g_big_lock.owner = -1;
    __atomic_store_n(&g_big_lock.taken, 0u, __ATOMIC_RELEASE);
}

class IrqGuard {
public:
    IrqGuard() {
        asm volatile("pushfq; popq %0; cli" : "=r"(flags_) : : "memory");
        locked_ = big_lock_acquire();
    }
    ~IrqGuard() {
        if (locked_) big_lock_release();
        if (flags_ & (1u << 9)) asm volatile("sti" : : : "memory");
    }
    IrqGuard(const IrqGuard&) = delete;
    IrqGuard& operator=(const IrqGuard&) = delete;
private:
    uint64_t flags_;
    bool locked_;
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
