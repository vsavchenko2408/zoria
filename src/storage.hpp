// Збирає все разом: диски AHCI -> розділи (MBR/GPT) -> файлові системи -> VFS.
#pragma once

namespace storage {

void init();          // знайти диски, розділи, підмонтувати FAT
void print_disks();   // команда disks

} // namespace storage
