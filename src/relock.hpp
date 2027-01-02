// Замок для файлової системи й диска: той самий потік може взяти його кілька разів (перелік теки
// викликає інші операції), решта чекають, віддаючи процесор. Якщо власника зупинили посеред
// операції (kill), замок переходить до наступного — диск не лишається заблокованим назавжди.
#pragma once
#include "lock.hpp"
#include "scheduler.hpp"

class ReLock {
public:
    void lock() {
        const uint32_t me = self();
        for (;;) {
            {
                IrqGuard g;
                if (!depth_ || owner_ == me || !sched::alive(owner_)) {
                    if (depth_ && owner_ != me) depth_ = 0;
                    owner_ = me;
                    depth_ = depth_ + 1;
                    return;
                }
            }
            sched::yield();
        }
    }
    void unlock() { IrqGuard g; if (depth_) depth_ = depth_ - 1; }
private:
    static uint32_t self() { const sched::Thread* t = sched::current(); return t ? uint32_t(t->id) : 0xFFFFFFFFu; }
    volatile uint32_t owner_ = 0;
    volatile int depth_ = 0;
};

class ReLockGuard {
public:
    explicit ReLockGuard(ReLock& l) : l_(l) { l_.lock(); }
    ~ReLockGuard() { l_.unlock(); }
    ReLockGuard(const ReLockGuard&) = delete;
    ReLockGuard& operator=(const ReLockGuard&) = delete;
private:
    ReLock& l_;
};
