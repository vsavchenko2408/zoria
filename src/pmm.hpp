// PMM — менеджер ФІЗИЧНОЇ пам'яті. Ділить усю оперативну пам'ять на сторінки
// по 4 КБ і пам'ятає, які з них вільні (бітова карта: 1 біт = 1 сторінка).
#pragma once
#include <stdint.h>
#include <stddef.h>

struct limine_memmap_response;

namespace pmm {

constexpr uint64_t kPageSize = 4096;

void init(const limine_memmap_response* memmap, uint64_t hhdm_offset);

// Повертає фізичну адресу вільної сторінки або 0, якщо пам'ять скінчилась.
uint64_t alloc_page();
// Сторінка з фізичною адресою нижче limit (для старих DMA-контролерів, що бачать лише 4 ГБ).
uint64_t alloc_page_below(uint64_t limit);
// Кілька сторінок поспіль (для кілець DMA, яким потрібна неперервна пам'ять), нижче limit.
uint64_t alloc_pages_below(uint64_t count, uint64_t limit);
uint64_t low_page();              // вільна сторінка нижче 1 МБ (бітова карта її не видає) або 0
void free_page(uint64_t phys);

uint64_t total_pages();   // сторінок, якими керує PMM
uint64_t used_pages();

// Уся фізична пам'ять видна ядру через "пряме відображення" (HHDM):
// віртуальна адреса = фізична + зсув.
uint64_t hhdm_offset();
template <typename T = void>
T* phys_to_virt(uint64_t phys) { return reinterpret_cast<T*>(phys + hhdm_offset()); }

} // namespace pmm
