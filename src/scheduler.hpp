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
};

void init();                                       // поточний код стає потоком "kernel"
Thread* spawn(const char* name, EntryFn fn, void* arg = nullptr, bool critical = false);
Thread* current();
bool running();                                    // чи вже працює планувальник

void yield();
void sleep_ms(uint64_t ms);
[[noreturn]] void exit();
bool kill(uint32_t id);
void reap_dead();                                  // звільнити пам'ять завершених потоків

void on_tick();                                    // з переривання таймера

// Обхід списку потоків (для команди ps і системного монітора).
int count();
const Thread* at(int index);
uint64_t idle_percent();                           // за останню секунду

} // namespace sched
