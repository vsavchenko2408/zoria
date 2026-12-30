// Кілька ядер процесора (SMP). Головне ядро (BSP) запускає друге (AP) через його локальний APIC:
// INIT і два STARTUP з адресою трампліна (той самий код, що й для пробудження зі сну).
#pragma once
#include <stdint.h>

namespace smp {

constexpr int kMaxCpus = 4;

void start();              // знайти ядра й запустити другі (фоновий потік, після ACPI)
int count();               // скільки ядер працює
const char* problem();     // чому друге ядро не запустилось (nullptr — усе гаразд)

void lapic_eoi(); void kick(int cpu);          // кінець переривання від локального APIC (таймер ядра)
void ap_tick();            // таймер другого ядра: перемкнути потік

// Сон: зупинити другі ядра (вони вимкнуться разом з процесором) і запустити знову після.
void park();
void restart();
uint64_t busy_percent(int cpu); uint64_t work_seconds(int cpu);   // завантаження ядра за останню секунду

} // namespace smp
