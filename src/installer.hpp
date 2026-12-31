// Встановлення Зорі на диск: FAT32 на розділі "ZORIA BOOT" + завантажувач Limine у MBR.
// Після цього ноутбук стартує із SSD, а нові версії ставляться з флешки без dd.
#pragma once
#include <stdint.h>

namespace installer {

// Що завантажив Limine: саме ядро, initrd і рядок параметрів.
void set_boot_files(const void* kernel, uint64_t kernel_size,
                    const void* initrd, uint64_t initrd_size, const char* cmdline);

// Ядро запущене пунктом меню "update from USB stick" (параметр "update").
bool update_requested();

// Записати поточну версію на диск index. log — куди писати кроки.
bool install(int index, void (*log)(const char* text));

// Меню Limine при старті: сховане (будь-яка клавіша в перші 2 с його показує) або завжди видиме.
bool boot_menu_hidden(int index);
bool set_boot_menu(int index, bool hidden, void (*log)(const char* text));

} // namespace installer
