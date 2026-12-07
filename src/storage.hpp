// Збирає все разом: диски AHCI -> розділи (MBR/GPT) -> файлові системи -> VFS.
#pragma once
#include <stdint.h>

namespace storage {

void init();          // знайти диски, розділи, підмонтувати FAT і ext2
void rescan();        // перечитати розділи (після форматування)
void print_disks();   // команда disks

int disk_count();
const char* disk_model(int index);
uint64_t disk_sectors(int index);

// Стерти диск: нова таблиця GPT (512 МБ під завантажувач + решта під ext2) і порожня ext2.
bool format_disk(int index, void (*progress)(unsigned percent));

} // namespace storage
