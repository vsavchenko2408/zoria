// VMM — менеджер ВІРТУАЛЬНОЇ пам'яті. Будує власні таблиці сторінок x86_64
// (4 рівні: PML4 -> PDPT -> PD -> PT) і вирішує, яка віртуальна адреса
// показує на яку фізичну, і з якими правами (запис, виконання).
#pragma once
#include <stdint.h>

struct limine_memmap_response;

namespace vmm {

enum Flags : uint64_t {
    Present      = 1ull << 0,
    Writable     = 1ull << 1,
    User         = 1ull << 2,
    WriteThrough = 1ull << 3,
    NoCache      = 1ull << 4,
    Huge         = 1ull << 7,   // сторінка 2 МБ (на рівні PD)
    NoExecute    = 1ull << 63,  // заборонити виконання коду (біт XD/NX)
};

struct KernelLocation {
    uint64_t physical_base;
    uint64_t virtual_base;
};

// Створити нові таблиці, відобразити ядро і всю фізичну пам'ять, увімкнути їх.
void init(const limine_memmap_response* memmap, KernelLocation kernel);

bool map_page(uint64_t virt, uint64_t phys, uint64_t flags);   // 4 КБ
void unmap_page(uint64_t virt);
uint64_t translate(uint64_t virt);   // віртуальна -> фізична (0, якщо не відображено)

bool nx_supported();
uint64_t kernel_cr3();

// Адресні простори програм (значення — фізична адреса їхньої PML4, тобто CR3).
uint64_t create_address_space();
bool map_user(uint64_t space, uint64_t virt, uint64_t phys, uint64_t flags);
uint64_t translate_in(uint64_t space, uint64_t virt);
uint64_t user_pages(uint64_t space);              // сторінок програми (для монітора)
void destroy_address_space(uint64_t space);

} // namespace vmm
