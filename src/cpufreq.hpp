// Керування частотою процесора (Enhanced SpeedStep): коли роботи мало —
// нижча частота і напруга, отже менше тепла і довше живе батарея.
// Таблицю станів (P-states) дає BIOS через ACPI (_PSS), перемикаємо через MSR 0x199.
#pragma once
#include <stdint.h>

namespace cpufreq {

enum class Mode { Auto, Fast, Slow };

constexpr int kMaxStates = 8;

struct Info {
    bool available;            // чи вдалося отримати таблицю станів
    int count;                 // скільки станів
    uint32_t mhz[kMaxStates];  // частоти, від найбільшої до найменшої
    int current;               // поточний стан (індекс у mhz)
    Mode mode;
    const char* note;          // чому недоступно
};

void init();                   // викликає потік ACPI після ініціалізації uACPI
void tick(unsigned busy_percent);   // раз на секунду: вибрати стан за навантаженням
void set_mode(Mode m);
Info info();
uint32_t current_mhz();        // 0, якщо невідомо
uint32_t control_value();      // значення для IA32_PERF_CTL (друге ядро повторює його) або 0

} // namespace cpufreq
