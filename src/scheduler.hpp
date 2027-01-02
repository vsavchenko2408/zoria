// Планувальник: витісняюча багатозадачність (preemptive multitasking).
// Кожні 10 мс таймер перериває поточний потік, і планувальник передає процесор
// наступному готовому потоку по колу (round-robin). Потоки поки що — потоки ядра.
#pragma once
#include <stdint.h>

namespace sched {

using EntryFn = void (*)(void* arg);

enum class State : uint8_t { Ready, Running, Sleeping, Dead };

struct Thread {
    uint32_t id;
    char name[24];
    State state;
    bool critical;          // якщо такий потік падає — це kernel panic
    uint64_t rsp;           // збережений вказівник стека
    uint8_t* stack;         // nullptr для потоку завантаження
    uint64_t wake_tick;
    uint64_t ticks_used;    // скільки тиків процесора спожив
    uint64_t ticks_window, ticks_last_window; // для відсотків завантаження
    void (*on_crash)();     // що робити, якщо потік упав (наприклад, перезапустити)
    uint64_t cr3;           // адресний простір програми (0 — простір ядра)
    uint64_t kstack_top;    // верх стеку ядра цього потоку (для TSS.rsp0)
    void* process;          // для потоків-програм: їхній Process
    void (*on_reap)(Thread*); // викликається, коли потік остаточно прибирають
    void* con;              // куди друкує потік (Console*), nullptr — системний журнал
    void* terminal;         // вікно терміналу, якому належить потік (для клавіатури)
    void* shell;            // стан оболонки, якщо це потік оболонки
    uint8_t* fpu;           // 512 байтів стану FPU/SSE (FXSAVE), вирівняні на 16
    uint8_t* fpu_raw;       // як виділено (для delete[])
    int lock_depth;         // великий замок ядра: скільки IrqGuard було вкладено, коли потік зупинився
    bool in_user;           // виконує код програми (не ядра): лише такі потоки бере друге ядро
};

void init();                                       // поточний код стає потоком "kernel"
Thread* spawn(const char* name, EntryFn fn, void* arg = nullptr, bool critical = false, uint64_t cr3 = 0);
Thread* current();
bool running();                                    // чи вже працює планувальник

void yield();
// Сон: поки пристрої прокидаються, працює лише один потік (решта чекає).
void freeze_others(bool on);
bool is_idle();                                    // поточне ядро простоює
void schedule_from_tick();                         // таймер другого ядра: облік і перемикання
void ap_enter(int cpu_index);                      // друге ядро стало до роботи
void to_first_core();
void kicked();                                     // переривання від іншого ядра: переглянути чергу                              // потік входить у ядро: продовжити на першому ядрі
void sleep_ms(uint64_t ms);
[[noreturn]] void exit();
bool kill(uint32_t id);
bool alive(uint32_t id);                           // потік існує і може працювати (не завершений, не заморожений)
void reap_dead();                                  // звільнити пам'ять завершених потоків

void on_tick();                                    // з переривання таймера

// Обхід списку потоків (для команди ps і системного монітора).
int count();
const Thread* at(int index);
uint64_t idle_percent();                           // за останню секунду

} // namespace sched
