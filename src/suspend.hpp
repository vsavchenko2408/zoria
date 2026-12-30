// Сон (ACPI S3): ноутбук "засинає", пам'ять зберігається; кнопка живлення будить.
#pragma once

namespace suspend {

bool supported();          // ACPI готовий і є місце для коду пробудження
bool enter();              // заснути; повертається після пробудження (true) або одразу з помилкою (false)
const char* problem();     // чому не вийшло
int count();               // скільки разів спали з моменту запуску
unsigned long trampoline(unsigned long target);   // код старту в реальному режимі (< 1 МБ) з переходом на target

} // namespace suspend
