#include "lock.hpp"
#include "pmm.hpp"
#include "limine.h"

extern "C" void* memset(void*, int, size_t);

namespace pmm {

namespace {

uint64_t g_hhdm = 0;
uint64_t* g_bitmap = nullptr; // біт = 1 — сторінка зайнята
uint64_t g_page_count = 0;    // скільки сторінок покриває карта
uint64_t g_total = 0;         // скільки з них справді вільна RAM на старті
uint64_t g_used = 0;
uint64_t g_next_hint = 0;     // з якого слова починати пошук (next-fit)

void set_bit(uint64_t page)   { g_bitmap[page / 64] |= (1ull << (page % 64)); }
void clear_bit(uint64_t page) { g_bitmap[page / 64] &= ~(1ull << (page % 64)); }
bool test_bit(uint64_t page)  { return g_bitmap[page / 64] & (1ull << (page % 64)); }

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

} // namespace

uint64_t g_low_page = 0;     // сторінка нижче 1 МБ (для трампліна пробудження після сну)

void init(const limine_memmap_response* memmap, uint64_t hhdm_offset) {
    g_hhdm = hhdm_offset;
    for (uint64_t i = 0; i < memmap->entry_count && !g_low_page; ++i) {
        const auto* e = memmap->entries[i];
        if (e->type != LIMINE_MEMMAP_USABLE || e->base >= 0x9F000) continue;
        uint64_t p = align_up(e->base < 0x8000 ? 0x8000 : e->base, kPageSize);
        if (p + kPageSize <= e->base + e->length && p + kPageSize <= 0x9F000) g_low_page = p;
    }

    // 1. Знайти найвищу адресу звичайної RAM — під неї рахуємо розмір карти.
    uint64_t top = 0;
    for (uint64_t i = 0; i < memmap->entry_count; ++i) {
        const auto* e = memmap->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE && e->base + e->length > top) top = e->base + e->length;
    }
    g_page_count = top / kPageSize;
    const uint64_t bitmap_bytes = align_up(align_up(g_page_count, 64) / 8, kPageSize);

    // 2. Покласти саму карту в перший вільний шматок, де вона поміститься.
    uint64_t bitmap_phys = 0;
    for (uint64_t i = 0; i < memmap->entry_count; ++i) {
        const auto* e = memmap->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE && e->length >= bitmap_bytes && e->base >= 0x100000) {
            bitmap_phys = e->base;
            break;
        }
    }
    g_bitmap = phys_to_virt<uint64_t>(bitmap_phys);

    // 3. Спершу вважаємо зайнятим УСЕ, потім звільняємо тільки справжню RAM.
    memset(g_bitmap, 0xFF, bitmap_bytes);
    g_used = g_page_count;
    for (uint64_t i = 0; i < memmap->entry_count; ++i) {
        const auto* e = memmap->entries[i];
        if (e->type != LIMINE_MEMMAP_USABLE) continue;
        for (uint64_t p = align_up(e->base, kPageSize) / kPageSize;
             p < (e->base + e->length) / kPageSize; ++p) {
            clear_bit(p);
            --g_used;
            ++g_total;
        }
    }

    // 4. Перший мегабайт не чіпаємо (історично там BIOS і всяке старе залізо),
    //    і сторінки під саму карту теж зайняті.
    for (uint64_t p = 0; p < 0x100000 / kPageSize && p < g_page_count; ++p)
        if (!test_bit(p)) { set_bit(p); ++g_used; }
    for (uint64_t p = bitmap_phys / kPageSize; p < (bitmap_phys + bitmap_bytes) / kPageSize; ++p)
        if (!test_bit(p)) { set_bit(p); ++g_used; }
}

uint64_t alloc_page() {
    IrqGuard guard; // захист від втручання інших потоків
    const uint64_t words = (g_page_count + 63) / 64;
    for (uint64_t n = 0; n < words; ++n) {
        const uint64_t w = (g_next_hint + n) % words;
        if (g_bitmap[w] == ~0ull) continue; // усі 64 сторінки зайняті — швидко пропускаємо
        for (unsigned bit = 0; bit < 64; ++bit) {
            const uint64_t page = w * 64 + bit;
            if (page >= g_page_count) break;
            if (!test_bit(page)) {
                set_bit(page);
                ++g_used;
                g_next_hint = w;
                return page * kPageSize;
            }
        }
    }
    return 0; // пам'ять скінчилась
}

uint64_t low_page() { return g_low_page; }

uint64_t alloc_page_below(uint64_t limit) {
    IrqGuard guard;
    const uint64_t max_page = limit / kPageSize < g_page_count ? limit / kPageSize : g_page_count;
    for (uint64_t page = 0x100000 / kPageSize; page < max_page; ++page) {
        if (g_bitmap[page / 64] == ~0ull) { page |= 63; continue; }
        if (!test_bit(page)) {
            set_bit(page);
            ++g_used;
            return page * kPageSize;
        }
    }
    return 0;
}

uint64_t alloc_pages_below(uint64_t count, uint64_t limit) {
    if (!count) return 0;
    IrqGuard guard;
    const uint64_t max_page = limit / kPageSize < g_page_count ? limit / kPageSize : g_page_count;
    uint64_t run = 0;
    for (uint64_t page = 0x100000 / kPageSize; page < max_page; ++page) {
        if (test_bit(page)) { run = 0; continue; }
        if (++run == count) {
            const uint64_t first = page + 1 - count;
            for (uint64_t p = first; p <= page; ++p) set_bit(p);
            g_used += count;
            return first * kPageSize;
        }
    }
    return 0;
}

void free_page(uint64_t phys) {
    IrqGuard guard; // захист від втручання інших потоків
    const uint64_t page = phys / kPageSize;
    if (page >= g_page_count || !test_bit(page)) return; // захист від подвійного звільнення
    clear_bit(page);
    --g_used;
}

uint64_t total_pages() { return g_total; }
uint64_t used_pages()  { return g_used - (g_page_count - g_total); }
uint64_t hhdm_offset() { return g_hhdm; }

} // namespace pmm
