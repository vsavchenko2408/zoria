#include "lock.hpp"
#include "heap.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "console.hpp"
#include "io.hpp"

namespace heap {

namespace {

// Купа живе у власному діапазоні віртуальних адрес і росте вгору.
constexpr uint64_t kHeapBase = 0xFFFFC00000000000ull;
constexpr uint64_t kAlign = 16;
constexpr uint32_t kMagic = 0x2041A0F5; // "мітка" для виявлення пошкоджень

struct Block {
    uint64_t size;   // розмір корисної частини (без заголовка)
    Block* prev;     // сусіди в пам'яті — щоб зливати вільні блоки
    Block* next;
    uint32_t magic;
    uint32_t free;
};
static_assert(sizeof(Block) % kAlign == 0);

Block* g_first = nullptr;
Block* g_last = nullptr;
uint64_t g_end = kHeapBase; // кінець відображеної області

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

[[noreturn]] void corrupted(const char* what, const void* p) {
    console.set_color({255, 90, 90});
    console.print("\n*** HEAP ERROR: ").print(what).print(" at ").hex(reinterpret_cast<uint64_t>(p), 16).print(" ***\n");
    console.flush(); // показати повідомлення, навіть якщо працює віконна система
    io::halt_forever();
}

// Відобразити ще сторінок у кінець купи.
bool grow(uint64_t bytes) {
    const uint64_t new_end = align_up(g_end + bytes, pmm::kPageSize);
    for (uint64_t v = g_end; v < new_end; v += pmm::kPageSize) {
        const uint64_t phys = pmm::alloc_page();
        if (!phys || !vmm::map_page(v, phys, vmm::Writable | vmm::NoExecute)) return false;
    }
    const uint64_t added = new_end - g_end;
    const uint64_t old_end = g_end;
    g_end = new_end;

    if (g_last && g_last->free) {
        g_last->size += added;                 // розширити останній вільний блок
    } else {
        auto* b = reinterpret_cast<Block*>(old_end);
        *b = {added - sizeof(Block), g_last, nullptr, kMagic, 1};
        if (g_last) g_last->next = b; else g_first = b;
        g_last = b;
    }
    return true;
}

// Розрізати блок, якщо залишок достатньо великий для ще одного блока.
void split(Block* b, uint64_t size) {
    if (b->size < size + sizeof(Block) + kAlign) return;
    auto* rest = reinterpret_cast<Block*>(reinterpret_cast<uint8_t*>(b + 1) + size);
    *rest = {b->size - size - sizeof(Block), b, b->next, kMagic, 1};
    if (b->next) b->next->prev = rest; else g_last = rest;
    b->next = rest;
    b->size = size;
}

// Злити блок з наступним, якщо обидва вільні.
void merge_with_next(Block* b) {
    Block* n = b->next;
    if (!n || !n->free) return;
    b->size += sizeof(Block) + n->size;
    b->next = n->next;
    if (n->next) n->next->prev = b; else g_last = b;
    n->magic = 0;
}

} // namespace

[[noreturn]] void out_of_memory(size_t size) {
    console.set_color({255, 90, 90});
    console.print("\n*** OUT OF MEMORY: new(").dec(size).print(") failed ***\n");
    console.flush(); // показати повідомлення, навіть якщо працює віконна система
    io::halt_forever();
}

void init() { grow(64 * 1024); }

void* alloc(size_t size) {
    IrqGuard guard; // захист від втручання інших потоків
    if (size == 0) size = 1;
    size = align_up(size, kAlign);

    for (int attempt = 0; attempt < 2; ++attempt) {
        for (Block* b = g_first; b; b = b->next) {   // first-fit: перший блок, що підходить
            if (b->magic != kMagic) corrupted("bad block header", b);
            if (b->free && b->size >= size) {
                split(b, size);
                b->free = 0;
                return b + 1;
            }
        }
        if (!grow(size + sizeof(Block))) return nullptr;
    }
    return nullptr;
}

void free(void* ptr) {
    IrqGuard guard; // захист від втручання інших потоків
    if (!ptr) return;
    Block* b = static_cast<Block*>(ptr) - 1;
    if (b->magic != kMagic) corrupted("free() of a bad pointer", ptr);
    if (b->free) corrupted("double free", ptr);
    b->free = 1;
    merge_with_next(b);
    if (b->prev && b->prev->free) merge_with_next(b->prev);
}

Stats stats() {
    IrqGuard guard; // захист від втручання інших потоків
    Stats s{g_end - kHeapBase, 0, 0, 0, 0};
    for (Block* b = g_first; b; b = b->next) {
        ++s.blocks;
        if (b->free) { ++s.free_blocks; s.free_bytes += b->size; }
        else s.used_bytes += b->size;
    }
    return s;
}

} // namespace heap

// ---- new / delete для всього ядра ---------------------------------------------
void* operator new(size_t size) {
    void* p = heap::alloc(size);
    if (!p) heap::out_of_memory(size); // винятків у ядрі немає — зупиняємось з повідомленням
    return p;
}
void* operator new[](size_t size) { return operator new(size); }
void operator delete(void* p) noexcept { heap::free(p); }
void operator delete[](void* p) noexcept { heap::free(p); }
void operator delete(void* p, size_t) noexcept { heap::free(p); }
void operator delete[](void* p, size_t) noexcept { heap::free(p); }
