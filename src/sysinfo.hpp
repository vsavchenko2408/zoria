// Відомості про систему: процесор, пам'ять, екран.
#pragma once
#include <stdint.h>

namespace sysinfo {

void set_memory(uint64_t usable_bytes);
void set_screen(uint64_t width, uint64_t height, uint16_t bpp);
void print();

} // namespace sysinfo
