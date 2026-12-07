// PCI — шина, через яку підключено майже все залізо: відеокарта, диск, USB, Wi-Fi.
// Опитуємо кожен слот і друкуємо, хто там сидить.
#pragma once
#include <stdint.h>

namespace pci {

uint32_t read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t offset);
void write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t offset, uint32_t value);

// Обходить усі шини/пристрої/функції й друкує список у консоль.
// Повертає кількість знайдених пристроїв.
unsigned print_all_devices();

} // namespace pci
