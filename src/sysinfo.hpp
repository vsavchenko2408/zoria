// Відомості про систему: процесор, пам'ять, екран.
#pragma once
#include <stdint.h>

struct limine_video_mode;

namespace sysinfo {

void set_memory(uint64_t usable_bytes);
void set_screen(uint64_t width, uint64_t height, uint16_t bpp);
void print();
void cpu_name(char out[49]);   // назва процесора з CPUID, без пробілів на початку
void screen_size(uint64_t& w, uint64_t& h);

// Список відеорежимів, які BIOS відеокарти (VBE) повідомив завантажувачу.
void set_video_modes(uint64_t count, ::limine_video_mode** modes);
void print_video_modes();

} // namespace sysinfo
