#include "scheduler.hpp"
#include "timer.hpp"
#include "lock.hpp"
#include "cpu.hpp"
#include "vmm.hpp"

extern "C" void switch_context(uint64_t* save_rsp, uint64_t new_rsp);
extern "C" void thread_trampoline();

namespace sched {

namespace {

constexpr int kMaxThreads = 64;
constexpr uint64_t kStackSize = 32 * 1024;

Thread* g_threads[kMaxThreads] = {};
int g_count = 0;
Thread* g_current = nullptr;
Thread* g_idle = nullptr;
uint32_t g_next_id = 0;
bool g_running = false;

uint64_t g_window_start = 0;

void copy_name(char* dst, const char* src) {
    int i = 0;
    for (; src[i] && i < 23; ++i) dst[i] = src[i];
    dst[i] = '\0';
}

// Прибрати мертві потоки (крім поточного — він ще стоїть на своєму стеку).
void reap() {
    int w = 0;
    for (int r = 0; r < g_count; ++r) {
        Thread* t = g_threads[r];
        if (t->state == State::Dead && t != g_current) {
            if (t->on_reap) t->on_reap(t);   // наприклад, звільнити пам'ять програми
            delete[] t->stack;
            delete[] t->fpu_raw;
            delete t;
        } else {
            g_threads[w++] = t;
        }
    }
    for (int i = w; i < g_count; ++i) g_threads[i] = nullptr;
    g_count = w;
}

Thread* g_only = nullptr;                 // заморозка на час сну/пробудження

// Вибрати наступний потік по колу. Викликати з вимкненими перериваннями.
void schedule() {
    if (!g_running) return;
    int start = 0;
    while (start < g_count && g_threads[start] != g_current) ++start;

    Thread* next = nullptr;
    if (g_only) next = (g_only->state == State::Ready || g_only->state == State::Running) ? g_only : g_idle;   // заморозка
    else for (int i = 1; i <= g_count; ++i) {
        Thread* t = g_threads[(start + i) % g_count];
        if (t != g_idle && (t->state == State::Ready || (t == g_current && t->state == State::Running))) {
            next = t;
            break;
        }
    }
    if (!next) next = g_idle; // нікому працювати — простоюємо

    if (next == g_current) return;
    Thread* prev = g_current;

    // Стек ядра для переривань з програми і адресний простір нового потоку.
    cpu::set_kernel_stack(next->kstack_top);
    static uint64_t loaded_cr3 = 0;
    const uint64_t want = next->cr3 ? next->cr3 : vmm::kernel_cr3();
    if (want != loaded_cr3) {
        asm volatile("mov %0, %%cr3" : : "r"(want) : "memory");
        loaded_cr3 = want;
    }
    if (prev->state == State::Running) prev->state = State::Ready;
    next->state = State::Running;
    g_current = next;
    asm volatile("fxsave64 (%0)" : : "r"(prev->fpu) : "memory");
    asm volatile("fxrstor64 (%0)" : : "r"(next->fpu) : "memory");
    switch_context(&prev->rsp, next->rsp);
    // Сюди потік prev повернеться, коли його знову оберуть.
}

// Стан FPU/SSE кожного потоку: зберігаємо при кожному перемиканні (просто і надійно;
// FXSAVE/FXRSTOR — кілька сотень тактів, на тлі 10 мс кванту це дрібниця).
alignas(16) uint8_t g_fpu_initial[512];

void give_fpu_area(Thread* t) {
    t->fpu_raw = new uint8_t[512 + 16];
    t->fpu = reinterpret_cast<uint8_t*>((reinterpret_cast<uint64_t>(t->fpu_raw) + 15) & ~0xFull);
    for (int i = 0; i < 512; ++i) t->fpu[i] = g_fpu_initial[i];
}

void idle_loop(void*) {
    for (;;) {
        { IrqGuard g; reap(); }
        asm volatile("sti; hlt");
    }
}

} // namespace

void init() {
    // Початковий стан для нових потоків: FPU після FNINIT, SSE — усі винятки замасковані.
    const uint32_t mxcsr = 0x1F80;
    asm volatile("fninit; ldmxcsr %0; fxsave64 %1" : : "m"(mxcsr), "m"(g_fpu_initial) : "memory");
    auto* t = new Thread{};
    give_fpu_area(t);
    t->id = g_next_id++;
    copy_name(t->name, "desktop");
    t->state = State::Running;
    t->critical = true;
    g_threads[g_count++] = t;
    g_current = t;

    g_idle = spawn("idle", idle_loop, nullptr, true);
    g_window_start = timer::ticks();
    g_running = true;
}

Thread* spawn(const char* name, EntryFn fn, void* arg, bool critical, uint64_t cr3) {
    IrqGuard guard;
    if (g_count >= kMaxThreads) return nullptr;

    auto* t = new Thread{};
    t->id = g_next_id++;
    copy_name(t->name, name);
    t->critical = critical;
    t->cr3 = cr3;
    t->stack = new uint8_t[kStackSize];
    give_fpu_area(t);
    // Нові потоки (зокрема програми, запущені з терміналу) друкують туди ж, що й батьківський.
    if (g_current) { t->con = g_current->con; t->terminal = g_current->terminal; }
    t->kstack_top = (reinterpret_cast<uint64_t>(t->stack + kStackSize)) & ~0xFull;

    // Готуємо стек так, ніби потік уже колись зупинився в switch_context:
    // далі лежать регістри, прапорці та адреса "повернення" — thread_trampoline.
    auto* top = reinterpret_cast<uint64_t*>((reinterpret_cast<uint64_t>(t->stack + kStackSize)) & ~0xFull);
    // Після ret у trampoline rsp має бути кратним 16 — тоді call усередині
    // trampoline дасть функції потоку правильно вирівняний стек (System V ABI).
    *--top = reinterpret_cast<uint64_t>(thread_trampoline);  // адреса для ret
    *--top = 0x002;                                          // RFLAGS (переривання ввімкне trampoline)
    *--top = 0;                                              // rbx
    *--top = 0;                                              // rbp
    *--top = reinterpret_cast<uint64_t>(fn);                 // r12 — функція
    *--top = reinterpret_cast<uint64_t>(arg);                // r13 — аргумент
    *--top = 0;                                              // r14
    *--top = 0;                                              // r15
    t->rsp = reinterpret_cast<uint64_t>(top);
    t->state = State::Ready;

    g_threads[g_count++] = t;
    return t;
}

Thread* current() { return g_current; }

void reap_dead() {
    IrqGuard guard;
    reap();
}
bool running() { return g_running; }

void freeze_others(bool on) { IrqGuard g; g_only = on ? g_current : nullptr; }

void yield() {
    IrqGuard guard;
    schedule();
}

void sleep_ms(uint64_t ms) {
    if (!g_running) { timer::sleep_ms(ms); return; }
    IrqGuard guard;
    const uint64_t ticks = (ms * timer::kHz + 999) / 1000;
    g_current->wake_tick = timer::ticks() + (ticks ? ticks : 1);
    g_current->state = State::Sleeping;
    schedule();
}

void exit() {
    asm volatile("cli");
    g_current->state = State::Dead;
    schedule();
    for (;;) asm volatile("hlt"); // сюди не повертаємось
}

bool kill(uint32_t id) {
    IrqGuard guard;
    for (int i = 0; i < g_count; ++i) {
        Thread* t = g_threads[i];
        if (t->id != id) continue;
        if (t->critical || t->state == State::Dead) return false;
        if (t->on_crash) t->on_crash(); // наприклад, оболонку одразу перезапускаємо
        if (t == g_current) exit();
        t->state = State::Dead;
        return true;
    }
    return false;
}

void on_tick() {
    if (!g_running) return;
    const uint64_t now = timer::ticks();
    ++g_current->ticks_used;
    ++g_current->ticks_window;

    if (now - g_window_start >= timer::kHz) { // раз на секунду — оновити статистику
        for (int i = 0; i < g_count; ++i) {
            g_threads[i]->ticks_last_window = g_threads[i]->ticks_window;
            g_threads[i]->ticks_window = 0;
        }
        g_window_start = now;
    }
    for (int i = 0; i < g_count; ++i) {
        Thread* t = g_threads[i];
        if (t->state == State::Sleeping && now >= t->wake_tick) t->state = State::Ready;
    }
    schedule(); // витіснення: час поточного потоку вийшов
}

int count() { return g_count; }
const Thread* at(int index) { return index < g_count ? g_threads[index] : nullptr; }

uint64_t idle_percent() {
    return g_idle ? g_idle->ticks_last_window * 100 / timer::kHz : 100;
}

} // namespace sched

extern "C" void thread_exit_current() { sched::exit(); }
