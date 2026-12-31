// Кілька ядер. Специфікація: Intel SDM, том 3, розділ 10 ("APIC"), 8.4 ("MP Initialization").
// Ядра знаходимо в таблиці ACPI MADT. Кожне друге ядро отримує свій стек, свій TSS і свій
// таймер (таймер локального APIC, вектор 48); переривання пристроїв (PIC) і далі йдуть на головне.
#include "smp.hpp"
#include "acpi.hpp"
#include "cpu.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "lock.hpp"
#include "timer.hpp"
#include "scheduler.hpp"
#include "suspend.hpp"
#include "cpufreq.hpp"
#include <uacpi/tables.h>
#include <uacpi/acpi.h>

BigLock g_big_lock = {0, -1, 0};

extern "C" {
volatile uint64_t g_ap_stack = 0, g_ap_cr0 = 0, g_ap_cr4 = 0, g_ap_cr3 = 0;
void ap_entry64();
}

namespace smp {

volatile bool g_on = false;

namespace {

constexpr uint64_t kLapicVirt = 0xFFFFD00004000000ull;
constexpr uint32_t L_ID = 0x20, L_EOI = 0xB0, L_SVR = 0xF0, L_ICR_LO = 0x300, L_ICR_HI = 0x310,
                   L_LVT_TIMER = 0x320, L_LVT_LINT0 = 0x350, L_LVT_LINT1 = 0x360,
                   L_TIMER_INIT = 0x380, L_TIMER_CUR = 0x390, L_TIMER_DIV = 0x3E0;
constexpr uint8_t kTimerVector = 48, kSpuriousVector = 49;

volatile uint32_t* g_lapic = nullptr;
uint8_t g_index_of[256];                 // номер ядра за ID його APIC
uint8_t g_apic_ids[kMaxCpus];
int g_cpus = 1;                          // знайдено в MADT
volatile int g_running = 1;              // скільки працює
uint32_t g_timer_count = 0;              // відлік таймера APIC на 10 мс
const char* g_problem = nullptr;
volatile int g_booted_index = -1;        // ядро, що щойно прокинулось, ставить свій номер
volatile bool g_park = false;
volatile int g_parked = 0;
uint64_t g_work_ticks[kMaxCpus], g_busy_ticks[kMaxCpus], g_busy_last[kMaxCpus], g_total_ticks[kMaxCpus], g_window[kMaxCpus];

uint32_t lr(uint32_t reg) { return g_lapic[reg / 4]; }
void lw(uint32_t reg, uint32_t v) { g_lapic[reg / 4] = v; }

void wait_icr() { for (int i = 0; i < 100000 && (lr(L_ICR_LO) & (1u << 12)); ++i) asm volatile("pause"); }
void delay_us(uint32_t us) { for (uint32_t i = 0; i < us; ++i) asm volatile("outb %%al, $0x80" : : "a"(0)); }   // ~1 мкс

bool map_lapic() {
    if (g_lapic) return true;
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1B));
    if (!(lo & (1u << 11))) return false;                       // APIC вимкнено в BIOS
    const uint64_t phys = (uint64_t(hi) << 32 | lo) & ~0xFFFull;
    vmm::map_page(kLapicVirt, phys, vmm::Writable | vmm::NoCache | vmm::WriteThrough | vmm::NoExecute);
    g_lapic = reinterpret_cast<volatile uint32_t*>(kLapicVirt);
    return true;
}

void find_cpus() {
    g_cpus = 0;
    uacpi_table t;
    if (uacpi_table_find_by_signature(ACPI_MADT_SIGNATURE, &t) != UACPI_STATUS_OK) return;
    auto* madt = static_cast<acpi_madt*>(t.ptr);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(madt->entries);
    const uint8_t* end = reinterpret_cast<const uint8_t*>(madt) + madt->hdr.length;
    const uint8_t bsp_id = uint8_t(lr(L_ID) >> 24);
    g_apic_ids[g_cpus++] = bsp_id;                               // головне — завжди номер 0
    while (p + 2 <= end && p[1] >= 2) {
        if (p[0] == ACPI_MADT_ENTRY_TYPE_LAPIC) {
            auto* e = reinterpret_cast<const acpi_madt_lapic*>(p);
            if ((e->flags & ACPI_PIC_ENABLED) && e->id != bsp_id && g_cpus < kMaxCpus) g_apic_ids[g_cpus++] = e->id;
        }
        p += p[1];
    }
    for (int i = 0; i < 256; ++i) g_index_of[i] = 0;
    for (int i = 0; i < g_cpus; ++i) g_index_of[g_apic_ids[i]] = uint8_t(i);
}

// Головне ядро: увімкнути свій APIC, але переривання PIC пропускати як і раніше
// (LINT0 — ExtINT, "віртуальний дріт"), LINT1 — NMI.
void setup_bsp_lapic() {
    lw(L_LVT_LINT0, 0x700);
    lw(L_LVT_LINT1, 0x400);
    lw(L_SVR, 0x100 | kSpuriousVector);
}

// Скільки відліків таймера APIC за 10 мс (за таймером PIT, що вже йде).
void calibrate() {
    lw(L_TIMER_DIV, 0x3);                                        // ділити на 16
    lw(L_LVT_TIMER, 0x10000 | kTimerVector);                     // замасковано
    const uint64_t t0 = timer::ticks();
    while (timer::ticks() == t0) asm volatile("pause");          // почати з межі тику
    lw(L_TIMER_INIT, 0xFFFFFFFF);
    const uint64_t t1 = timer::ticks();
    while (timer::ticks() < t1 + 10) asm volatile("pause");      // 100 мс
    const uint32_t used = 0xFFFFFFFF - lr(L_TIMER_CUR);
    lw(L_TIMER_INIT, 0);
    g_timer_count = used / 10;
}

bool boot_ap(int index) {
    const uint64_t stack = reinterpret_cast<uint64_t>(new uint8_t[32 * 1024]) + 32 * 1024;
    g_ap_stack = stack & ~0xFull;
    uint64_t cr0, cr4;
    asm volatile("mov %%cr0, %0" : "=r"(cr0));
    asm volatile("mov %%cr4, %0" : "=r"(cr4));
    g_ap_cr0 = cr0; g_ap_cr4 = cr4; g_ap_cr3 = vmm::kernel_cr3();
    const uint64_t tramp = suspend::trampoline(reinterpret_cast<uint64_t>(&ap_entry64));
    if (!tramp) { g_problem = "no memory below 1 MB for the start-up code"; return false; }
    g_booted_index = -1;
    const uint32_t dest = uint32_t(g_apic_ids[index]) << 24;
    lw(L_ICR_HI, dest); lw(L_ICR_LO, 0x4500);                    // INIT
    wait_icr();
    timer::sleep_ms(10);
    for (int k = 0; k < 2; ++k) {                                // STARTUP двічі (так велить Intel)
        lw(L_ICR_HI, dest); lw(L_ICR_LO, 0x4600 | uint32_t(tramp >> 12));
        wait_icr();
        delay_us(200);
    }
    for (int i = 0; i < 100 && g_booted_index != index; ++i) timer::sleep_ms(10);
    if (g_booted_index != index) { g_problem = "the second core did not start"; return false; }
    return true;
}

void start_thread(void*) {
    for (int i = 0; i < 300 && !acpi::ready(); ++i) sched::sleep_ms(100);
    if (!acpi::ready()) { g_problem = "ACPI is not ready"; return; }
    if (!map_lapic()) { g_problem = "the APIC is disabled"; return; }
    find_cpus();
    if (g_cpus < 2) { g_problem = g_cpus ? "only one core" : "no CPU list (MADT)"; g_cpus = 1; return; }
    setup_bsp_lapic();
    calibrate();
    if (!g_timer_count) { g_problem = "the core timer did not tick"; return; }
    g_on = true;                                                 // з цієї миті IrqGuard бере великий замок
    for (int i = 1; i < g_cpus; ++i) if (boot_ap(i)) g_running = g_running + 1;
    if (g_running == 1) g_on = false;
}

} // namespace

int cpu() {
    if (!g_on || !g_lapic) return 0;
    return g_index_of[g_lapic[L_ID / 4] >> 24];
}

void start() { sched::spawn("smp", start_thread, nullptr, false); }
int count() { return g_running; }
const char* problem() { return g_problem; }
void lapic_eoi() { if (g_lapic) lw(L_EOI, 0); }

// Переривання іншому ядру (вектор 50): "переглянь, кому працювати".
void kick(int c) {
    if (!g_on || c < 0 || c >= g_running || c == cpu()) return;
    wait_icr();
    lw(L_ICR_HI, uint32_t(g_apic_ids[c]) << 24);
    lw(L_ICR_LO, 0x4000 | 50);
}

uint64_t busy_percent(int c) {
    if (c < 0 || c >= kMaxCpus) return 0;
    return g_busy_last[c];
}

uint64_t work_seconds(int c) { return c >= 0 && c < kMaxCpus ? g_work_ticks[c] / timer::kHz : 0; }

void ap_tick() {
    const int me = cpu();
    ++g_total_ticks[me];
    if (!sched::is_idle()) { ++g_busy_ticks[me]; ++g_work_ticks[me]; }
    if (++g_window[me] >= uint64_t(timer::kHz)) {               // раз на секунду
        g_busy_last[me] = g_busy_ticks[me] * 100 / g_window[me];
        g_busy_ticks[me] = 0; g_window[me] = 0;
        const uint32_t ctl = cpufreq::control_value();           // частота — така ж, як у головного
        if (ctl) {
            uint32_t lo, hi;
            asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x199));
            if ((lo & 0xFFFF) != ctl) asm volatile("wrmsr" : : "c"(0x199), "a"((lo & ~0xFFFFu) | ctl), "d"(hi));
        }
    }
    if (g_park && sched::is_idle()) {                            // сон: стати й чекати вимкнення
        __atomic_add_fetch(&g_parked, 1, __ATOMIC_SEQ_CST);
        if (g_big_lock.owner == me) { g_big_lock.depth = 1; big_lock_release(); }
        for (;;) asm volatile("cli; hlt");
    }
    sched::schedule_from_tick();
}

void park() {
    if (g_running < 2) return;
    g_parked = 0;
    g_park = true;
    for (int i = 0; i < 100 && g_parked < g_running - 1; ++i) {
        // замок мусимо відпустити, інакше друге ядро не дійде до свого таймера
        sched::sleep_ms(10);
    }
    g_on = false;
    g_running = 1;
}

void restart() {
    if (g_cpus < 2 || !g_lapic) return;
    g_park = false;
    setup_bsp_lapic();
    g_on = true;
    for (int i = 1; i < g_cpus; ++i) if (boot_ap(i)) g_running = g_running + 1;
    if (g_running == 1) g_on = false;
}

} // namespace smp

// Друге ядро після трампліна (ap_entry64 у smp.asm): уже 64 біти, сторінки ядра, свій стек.
extern "C" [[noreturn]] void ap_main() {
    using namespace smp;
    const int me = g_index_of[g_lapic[L_ID / 4] >> 24];
    cpu::load_gdt_for(me);
    cpu::load_idt_only();
    cpu::enable_fpu();
    vmm::setup_pat();                                            // таблиця PAT — як на головному ядрі
    lw(L_SVR, 0x100 | kSpuriousVector);
    lw(L_LVT_LINT0, 0x10000);                                    // зовнішні переривання — лише головному
    lw(L_LVT_LINT1, 0x400);
    lw(L_TIMER_DIV, 0x3);
    lw(L_LVT_TIMER, 0x20000 | kTimerVector);                     // періодичний
    lw(L_TIMER_INIT, g_timer_count);
    sched::ap_enter(me);                                         // цей стек стає "простоєм" ядра
    g_booted_index = me;
    for (;;) asm volatile("sti; hlt");
}
