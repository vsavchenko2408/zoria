#include "lock.hpp"
#include "vmm.hpp"
#include "pmm.hpp"
#include "limine.h"

extern "C" void* memset(void*, int, size_t);

// Межі секцій ядра — їх задає linker.ld.
extern "C" char __text_start[], __text_end[];
extern "C" char __rodata_start[], __rodata_end[];
extern "C" char __data_start[], __kernel_end[];

namespace vmm {

namespace {

constexpr uint64_t kAddrMask = 0x000FFFFFFFFFF000ull; // біти фізичної адреси в записі
constexpr uint64_t k2MB = 2ull * 1024 * 1024;

uint64_t* g_pml4 = nullptr;   // віртуальна адреса (через HHDM)
uint64_t g_pml4_phys = 0;
bool g_nx = false;
uint64_t g_nx_mask = 0;       // NoExecute, якщо процесор його підтримує

uint64_t* table_at(uint64_t entry) { return pmm::phys_to_virt<uint64_t>(entry & kAddrMask); }

uint64_t* new_table() {
    const uint64_t phys = pmm::alloc_page();
    if (!phys) return nullptr;
    auto* t = pmm::phys_to_virt<uint64_t>(phys);
    memset(t, 0, pmm::kPageSize);
    return t;
}

// Отримати (або створити) таблицю наступного рівня.
uint64_t* next_level(uint64_t* table, unsigned index, bool create, bool user = false) {
    if (table[index] & Present) {
        if (user) table[index] |= User;   // шлях до сторінки програми має бути відкритий для кільця 3
        return table_at(table[index]);
    }
    if (!create) return nullptr;
    uint64_t* t = new_table();
    if (!t) return nullptr;
    // Проміжні рівні — максимально дозвільні; справжні права задає останній рівень.
    table[index] = (reinterpret_cast<uint64_t>(t) - pmm::hhdm_offset()) | Present | Writable | (user ? uint64_t(User) : 0);
    return t;
}

unsigned idx(uint64_t virt, unsigned level) { return (virt >> (12 + 9 * level)) & 0x1FF; }

uint64_t mask_flags(uint64_t flags) { return flags & ~(NoExecute & ~g_nx_mask); }

bool map_2mb(uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t* pdpt = next_level(g_pml4, idx(virt, 3), true);
    if (!pdpt) return false;
    uint64_t* pd = next_level(pdpt, idx(virt, 2), true);
    if (!pd) return false;
    pd[idx(virt, 1)] = phys | mask_flags(flags) | Huge | Present;
    return true;
}

void map_range(uint64_t virt_start, uint64_t virt_end, uint64_t phys_of_virt_start, uint64_t flags) {
    for (uint64_t v = virt_start; v < virt_end; v += pmm::kPageSize)
        map_page(v, phys_of_virt_start + (v - virt_start), flags);
}

uint64_t rdmsr(uint32_t msr) {
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return (uint64_t(hi) << 32) | lo;
}

void wrmsr(uint32_t msr, uint64_t v) {
    asm volatile("wrmsr" : : "c"(msr), "a"(uint32_t(v)), "d"(uint32_t(v >> 32)));
}

void enable_nx() {
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001));
    g_nx = d & (1u << 20);             // CPUID: процесор підтримує NX/XD
    if (!g_nx) return;
    constexpr uint32_t IA32_EFER = 0xC0000080;
    wrmsr(IA32_EFER, rdmsr(IA32_EFER) | (1u << 11)); // EFER.NXE = 1
    g_nx_mask = NoExecute;
}

bool g_pat = false;

uint64_t align_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }
uint64_t align_up(uint64_t v, uint64_t a)   { return (v + a - 1) & ~(a - 1); }

} // namespace

bool map_in(uint64_t* root, uint64_t virt, uint64_t phys, uint64_t flags) {
    const bool user = flags & User;
    uint64_t* pdpt = next_level(root, idx(virt, 3), true, user);
    if (!pdpt) return false;
    uint64_t* pd = next_level(pdpt, idx(virt, 2), true, user);
    if (!pd) return false;
    if (pd[idx(virt, 1)] & Huge) return false; // тут уже велика сторінка 2 МБ
    uint64_t* pt = next_level(pd, idx(virt, 1), true, user);
    if (!pt) return false;
    pt[idx(virt, 0)] = (phys & kAddrMask) | mask_flags(flags) | Present;
    asm volatile("invlpg (%0)" : : "r"(virt) : "memory"); // скинути кеш перекладу (TLB)
    return true;
}

bool map_page(uint64_t virt, uint64_t phys, uint64_t flags) {
    IrqGuard guard; // захист від втручання інших потоків
    return map_in(g_pml4, virt, phys, flags);
}

void unmap_page(uint64_t virt) {
    IrqGuard guard; // захист від втручання інших потоків
    uint64_t* pdpt = next_level(g_pml4, idx(virt, 3), false);
    uint64_t* pd = pdpt ? next_level(pdpt, idx(virt, 2), false) : nullptr;
    if (!pd || (pd[idx(virt, 1)] & Huge)) return;
    uint64_t* pt = next_level(pd, idx(virt, 1), false);
    if (!pt) return;
    pt[idx(virt, 0)] = 0;
    asm volatile("invlpg (%0)" : : "r"(virt) : "memory");
}

uint64_t translate(uint64_t virt) {
    uint64_t* pdpt = next_level(g_pml4, idx(virt, 3), false);
    if (!pdpt) return 0;
    uint64_t* pd = next_level(pdpt, idx(virt, 2), false);
    if (!pd) return 0;
    const uint64_t pde = pd[idx(virt, 1)];
    if (!(pde & Present)) return 0;
    if (pde & Huge) return (pde & kAddrMask & ~(k2MB - 1)) + (virt & (k2MB - 1));
    uint64_t* pt = table_at(pde);
    const uint64_t pte = pt[idx(virt, 0)];
    if (!(pte & Present)) return 0;
    return (pte & kAddrMask) + (virt & 0xFFF);
}

bool nx_supported() { return g_nx; }
uint64_t kernel_cr3() { return g_pml4_phys; }

// ---- Адресні простори програм ----------------------------------------------------
// Нижня половина (PML4 0..255) — своя в кожної програми, верхня (256..511) — ядро,
// спільне для всіх: ті самі таблиці, тому зміни в ядрі видно всім одразу.
uint64_t create_address_space() {
    IrqGuard guard;
    uint64_t* root = new_table();
    if (!root) return 0;
    for (int i = 256; i < 512; ++i) root[i] = g_pml4[i];
    return reinterpret_cast<uint64_t>(root) - pmm::hhdm_offset();
}

bool map_user(uint64_t space, uint64_t virt, uint64_t phys, uint64_t flags) {
    IrqGuard guard;
    if (virt >= 0x0000800000000000ull) return false;   // програмі — лише нижня половина
    return map_in(pmm::phys_to_virt<uint64_t>(space), virt, phys, flags | User);
}

uint64_t translate_in(uint64_t space, uint64_t virt) {
    uint64_t* root = pmm::phys_to_virt<uint64_t>(space);
    uint64_t* pdpt = next_level(root, idx(virt, 3), false);
    uint64_t* pd = pdpt ? next_level(pdpt, idx(virt, 2), false) : nullptr;
    uint64_t* pt = pd && !(pd[idx(virt, 1)] & Huge) ? next_level(pd, idx(virt, 1), false) : nullptr;
    if (!pt || !(pt[idx(virt, 0)] & Present)) return 0;
    return (pt[idx(virt, 0)] & kAddrMask) + (virt & 0xFFF);
}

// Скільки сторінок даних у нижній (програмній) половині — пам'ять програми.
uint64_t user_pages(uint64_t space) {
    uint64_t* root = pmm::phys_to_virt<uint64_t>(space);
    uint64_t n = 0;
    for (int i = 0; i < 256; ++i) {
        if (!(root[i] & Present)) continue;
        uint64_t* pdpt = table_at(root[i]);
        for (int j = 0; j < 512; ++j) {
            if (!(pdpt[j] & Present)) continue;
            uint64_t* pd = table_at(pdpt[j]);
            for (int k = 0; k < 512; ++k) {
                if (!(pd[k] & Present) || (pd[k] & Huge)) continue;
                uint64_t* pt = table_at(pd[k]);
                for (int l = 0; l < 512; ++l) n += (pt[l] & Present) ? 1 : 0;
            }
        }
    }
    return n;
}

void destroy_address_space(uint64_t space) {
    IrqGuard guard;
    uint64_t* root = pmm::phys_to_virt<uint64_t>(space);
    for (int i = 0; i < 256; ++i) {                 // лише половина програми!
        if (!(root[i] & Present)) continue;
        uint64_t* pdpt = table_at(root[i]);
        for (int j = 0; j < 512; ++j) {
            if (!(pdpt[j] & Present)) continue;
            uint64_t* pd = table_at(pdpt[j]);
            for (int k = 0; k < 512; ++k) {
                if (!(pd[k] & Present)) continue;
                uint64_t* pt = table_at(pd[k]);
                for (int l = 0; l < 512; ++l)
                    if (pt[l] & Present) pmm::free_page(pt[l] & kAddrMask);   // сторінки даних
                pmm::free_page(pd[k] & kAddrMask);
            }
            pmm::free_page(pdpt[j] & kAddrMask);
        }
        pmm::free_page(root[i] & kAddrMask);
    }
    pmm::free_page(space);
}

void init(const limine_memmap_response* memmap, KernelLocation kernel) {
    enable_nx();

    g_pml4 = new_table();
    g_pml4_phys = reinterpret_cast<uint64_t>(g_pml4) - pmm::hhdm_offset();

    // 1. Пряме відображення (HHDM) усієї фізичної пам'яті сторінками по 2 МБ.
    //    Мінімум 4 ГБ — там же лежать відеопам'ять і регістри пристроїв.
    uint64_t top = 4ull * 1024 * 1024 * 1024;
    for (uint64_t i = 0; i < memmap->entry_count; ++i) {
        const auto* e = memmap->entries[i];
        if (e->base + e->length > top) top = e->base + e->length;
    }
    const uint64_t hhdm = pmm::hhdm_offset();
    for (uint64_t phys = 0; phys < align_up(top, k2MB); phys += k2MB)
        map_2mb(hhdm + phys, phys, Writable | NoExecute);

    // 2. Ядро — кожна секція зі своїми правами. Тепер помилка на кшталт запису
    //    в код або виконання даних одразу дасть page fault, а не тиху поломку.
    auto phys_of = [&](const char* v) {
        return kernel.physical_base + (reinterpret_cast<uint64_t>(v) - kernel.virtual_base);
    };
    const auto start = [](const char* v) { return align_down(reinterpret_cast<uint64_t>(v), pmm::kPageSize); };
    const auto end   = [](const char* v) { return align_up(reinterpret_cast<uint64_t>(v), pmm::kPageSize); };

    // Запити Limine (перша сторінка ядра) — лише читання.
    map_range(kernel.virtual_base, start(__text_start), kernel.physical_base, NoExecute);
    map_range(start(__text_start), end(__text_end), phys_of(__text_start), 0);                  // код: читати+виконувати
    map_range(start(__rodata_start), end(__rodata_end), phys_of(__rodata_start), NoExecute);    // константи: лише читати
    map_range(start(__data_start), end(__kernel_end), phys_of(__data_start), Writable | NoExecute); // дані: читати+писати

    // 3. Створити заздалегідь усі таблиці верхньої половини (ядра). Тоді копії PML4
    //    у програмах завжди бачать ту саму верхню половину, навіть коли ядро
    //    пізніше відображає нову пам'ять (купа, драйвери).
    for (int i = 256; i < 512; ++i) next_level(g_pml4, unsigned(i), true);

    // 4. Перемкнутися на нові таблиці.
    asm volatile("mov %0, %%cr3" : : "r"(g_pml4_phys) : "memory");
    setup_pat();                                   // запис PAT 1 = write-combining (для відеопам'яті)
}

// ---- PAT: write-combining ------------------------------------------------------------------
// Типово PAT = 06 04 07 00 06 04 07 00 (WB, WT, UC-, UC, ...). Ставимо запис 1 = 01 (WC).
// Тоді сторінка з PWT=1, PCD=0 — write-combining. Ніде в ядрі PWT без PCD не використовується
// (регістри пристроїв мають PWT|PCD = запис 3 = UC, його не чіпаємо).
// Порядок як радить Intel SDM (розд. 11.12.4): скинути кеш, записати MSR, знову скинути кеш і TLB.
bool pat_supported() {
    uint32_t a, b, c, d;
    asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
    return d & (1u << 16);
}

void setup_pat() {
    if (!pat_supported()) return;
    constexpr uint32_t IA32_PAT = 0x277;
    const uint64_t want = 0x0007040600070106ull;
    if (rdmsr(IA32_PAT) == want) { g_pat = true; return; }
    uint64_t flags;
    asm volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    asm volatile("wbinvd" : : : "memory");
    wrmsr(IA32_PAT, want);
    asm volatile("wbinvd" : : : "memory");
    uint64_t cr3;
    asm volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) : : "memory");
    asm volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");
    g_pat = true;
}

bool set_write_combining(uint64_t phys, uint64_t length) {
    if (!g_pat || !length) return false;
    const uint64_t hhdm = pmm::hhdm_offset();
    const uint64_t first = align_down(phys, k2MB), last = align_up(phys + length, k2MB);
    for (uint64_t p = first; p < last; p += k2MB) {
        const uint64_t v = hhdm + p;
        uint64_t* pdpt = next_level(g_pml4, idx(v, 3), false);
        if (!pdpt) return false;
        uint64_t* pd = next_level(pdpt, idx(v, 2), false);
        if (!pd || !(pd[idx(v, 1)] & Huge)) return false;
    }
    asm volatile("wbinvd" : : : "memory");
    for (uint64_t p = first; p < last; p += k2MB) {
        const uint64_t v = hhdm + p;
        uint64_t* pd = next_level(next_level(g_pml4, idx(v, 3), false), idx(v, 2), false);
        uint64_t& e = pd[idx(v, 1)];
        e = (e & ~uint64_t(NoCache)) | WriteThrough;      // PWT=1, PCD=0 -> запис PAT 1 = WC
        asm volatile("invlpg (%0)" : : "r"(v) : "memory");
    }
    return true;
}

} // namespace vmm
