// Купа ядра (kmalloc/kfree) — на ній працюють new і delete.
// Список блоків: кожен блок має заголовок з розміром і прапорцем "вільний".
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace heap {

void init();
void* alloc(size_t size);
void free(void* ptr);

struct Stats {
    uint64_t mapped_bytes;  // скільки пам'яті купа взяла в PMM
    uint64_t used_bytes;    // зайнято корисними даними
    uint64_t free_bytes;
    uint64_t blocks, free_blocks;
};
Stats stats();

[[noreturn]] void out_of_memory(size_t size);

} // namespace heap
