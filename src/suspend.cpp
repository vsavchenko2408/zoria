// Сон (ACPI S3, "suspend to RAM"): пам'ять живиться, усе інше вимикається. Після натискання
// кнопки живлення (або відкриття кришки) BIOS запускає процесор з вектора пробудження —
// нашого трампліна (suspend.asm), і ми відновлюємо процесор і пристрої.
#include "suspend.hpp"
#include "acpi.hpp"
#include "cpu.hpp"
#include "pic.hpp"
#include "timer.hpp"
#include "keyboard.hpp"
#include "mouse.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "pci.hpp"
#include "io.hpp"
#include "lock.hpp"
#include "scheduler.hpp"
#include "ahci.hpp"
#include "hda.hpp"
#include "usb.hpp"
#include "sdhci.hpp"
#include "wifi.hpp"
#include "gm45.hpp"
#include "cpufreq.hpp"
#include "gui.hpp"
#include "smp.hpp"
#include "serial.hpp"
#include <uacpi/sleep.h>

extern "C" {
alignas(16) uint64_t g_suspend_ctx[16];     // див. suspend.asm: регістри, CR0/CR3/CR4, GDTR
int suspend_save();
void suspend_resume64();
extern uint8_t tramp_start[], tramp_end[], tramp_gdt[], tramp_gdtr[], tramp_jmp32[], tramp_base[], tramp_jmp64[],
               tramp_cr3[], tramp_efer[], tramp_target[];
}

namespace suspend {
namespace {

const char* g_problem = nullptr;
uint64_t g_tramp = 0;                         // фізична адреса трампліна (< 1 МБ)
int g_count = 0;

uint64_t rdmsr(uint32_t m) { uint32_t lo, hi; asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m)); return lo | uint64_t(hi) << 32; }

template <typename T> void put(uint64_t phys_base, const uint8_t* field, T v) {
    *reinterpret_cast<T*>(pmm::phys_to_virt<uint8_t>(phys_base) + (field - tramp_start)) = v;
}

// Трамплін і його власні таблиці сторінок: нижні 2 МБ один-в-один (там трамплін) + верхня
// половина ядра (туди стрибаємо). Таблиці мусять бути нижче 4 ГБ: CR3 пишеться в 32-бітному режимі.
bool prepare_trampoline() {
    static uint64_t pml4 = 0, pdpt = 0, pd = 0;
    const uint64_t low = pmm::low_page();
    const uint64_t size = uint64_t(tramp_end - tramp_start);
    if (!low || size > 4096) { g_problem = "no free memory below 1 MB for the wake-up code"; return false; }
    if (!pml4) pml4 = pmm::alloc_page_below(0x100000000ull);
    if (!pdpt) pdpt = pmm::alloc_page_below(0x100000000ull);
    if (!pd) pd = pmm::alloc_page_below(0x100000000ull);
    if (!pml4 || !pdpt || !pd) { g_problem = "out of memory"; return false; }
    auto* t4 = pmm::phys_to_virt<uint64_t>(pml4);
    auto* t3 = pmm::phys_to_virt<uint64_t>(pdpt);
    auto* t2 = pmm::phys_to_virt<uint64_t>(pd);
    for (int i = 0; i < 512; ++i) { t4[i] = 0; t3[i] = 0; t2[i] = 0; }
    const auto* k4 = pmm::phys_to_virt<uint64_t>(vmm::kernel_cr3());
    for (int i = 256; i < 512; ++i) t4[i] = k4[i];
    t4[0] = pdpt | 3;
    t3[0] = pd | 3;
    t2[0] = 0 | 0x83;                          // 2 МБ з адреси 0: присутня, запис, велика сторінка

    auto* dst = pmm::phys_to_virt<uint8_t>(low);
    for (uint64_t i = 0; i < size; ++i) dst[i] = tramp_start[i];
    put<uint32_t>(low, tramp_jmp32, uint32_t(low + uint64_t(tramp_jmp32 + 6 - tramp_start)));
    put<uint32_t>(low, tramp_base, uint32_t(low));
    put<uint32_t>(low, tramp_jmp64, uint32_t(low + uint64_t(tramp_jmp64 + 6 - tramp_start)));
    put<uint32_t>(low, tramp_gdtr + 2, uint32_t(low + uint64_t(tramp_gdt - tramp_start)));
    put<uint64_t>(low, tramp_cr3, pml4);
    put<uint64_t>(low, tramp_target, reinterpret_cast<uint64_t>(&suspend_resume64));
    g_tramp = low;
    return true;
}

// Конфігурація PCI: після сну адреси регістрів пристроїв можуть скинутися.
struct PciSave { uint8_t bus, dev, fn; uint32_t regs[16]; };
// Міст LPC (ISA): вище 64-го байта — адреса регістрів ACPI, номер IRQ для SCI, маршрути PIRQ.
// Прошивка після сну не завжди їх повертає, а без них не приходять події ACPI (кнопка живлення, кришка).
struct LpcSave { bool have; uint8_t bus, dev, fn; uint32_t regs[48]; };
LpcSave g_lpc{};
constexpr int kMaxPci = 64;
PciSave g_pci[kMaxPci];
int g_pci_count = 0;

void slog_hex(const char* m, uint32_t a, uint32_t b, uint32_t c) {
    auto hx = [](uint32_t v) { for (int i = 28; i >= 0; i -= 4) serial::put("0123456789abcdef"[(v >> i) & 15]); serial::put(' '); };
    for (; *m; ++m) serial::put(*m);
    hx(a); hx(b); hx(c); serial::put('\n');
}

void save_pci() {
    g_pci_count = 0;
    g_lpc.have = false;
    for (uint16_t bus = 0; bus < 256; ++bus)
        for (uint8_t dev = 0; dev < 32; ++dev)
            for (uint8_t fn = 0; fn < 8; ++fn) {
                const uint32_t id = pci::read32(uint8_t(bus), dev, fn, 0);
                if ((id & 0xFFFF) == 0xFFFF) { if (fn == 0) break; continue; }
                if (g_pci_count < kMaxPci) {
                    PciSave& s = g_pci[g_pci_count++];
                    s.bus = uint8_t(bus); s.dev = dev; s.fn = fn;
                    for (int r = 0; r < 16; ++r) s.regs[r] = pci::read32(uint8_t(bus), dev, fn, uint8_t(r * 4));
                    if (bus == 0 && (s.regs[2] >> 16) == 0x0601 && !g_lpc.have) {
                        g_lpc.have = true; g_lpc.bus = 0; g_lpc.dev = dev; g_lpc.fn = fn;
                        for (int r = 0; r < 48; ++r) g_lpc.regs[r] = pci::read32(0, dev, fn, uint8_t(0x40 + r * 4));
                    }
                }
                if (fn == 0 && !(pci::read32(uint8_t(bus), dev, 0, 0x0C) & 0x00800000)) break;
            }
}

void restore_pci() {
    for (int i = 0; i < g_pci_count; ++i) {
        const PciSave& s = g_pci[i];
        for (int r = 15; r >= 3; --r) {               // спершу адреси (BAR, номери шин), команда — останньою
            if (pci::read32(s.bus, s.dev, s.fn, uint8_t(r * 4)) != s.regs[r])
                pci::write32(s.bus, s.dev, s.fn, uint8_t(r * 4), s.regs[r]);
        }
        pci::write32(s.bus, s.dev, s.fn, 0x04, s.regs[1] & 0xFFFF);
    }
    if (g_lpc.have)
        for (int r = 0; r < 48; ++r) {
            const uint8_t off = uint8_t(0x40 + r * 4);
            const uint32_t now = pci::read32(0, g_lpc.dev, g_lpc.fn, off);
            if (now != g_lpc.regs[r]) {
                slog_hex("[s3] lpc reg ", off, now, g_lpc.regs[r]);
                pci::write32(0, g_lpc.dev, g_lpc.fn, off, g_lpc.regs[r]);
            }
        }
}

Mutex g_busy;

} // namespace

// Той самий трамплін запускає й друге ядро процесора (smp.cpp) — лише з іншою адресою переходу.
unsigned long trampoline(unsigned long target) {
    if (!prepare_trampoline()) return 0;
    put<uint64_t>(g_tramp, tramp_efer, rdmsr(0xC0000080) & ~(1ull << 10));
    put<uint64_t>(g_tramp, tramp_target, target);
    return g_tramp;
}

bool supported() { return acpi::ready() && pmm::low_page() != 0; }
const char* problem() { return g_problem; }
int count() { return g_count; }

namespace { void slog(const char* m) { for (; *m; ++m) serial::put(*m); serial::put('\n'); } }

bool enter() {
    MutexGuard one(g_busy);
    g_problem = nullptr;
    if (!acpi::ready()) { g_problem = "ACPI is not ready"; return false; }
    sched::freeze_others(true);
    slog("[s3] park");
    smp::park();                                     // друге ядро — зупинити (воно вимкнеться разом з процесором)
    if (!trampoline(reinterpret_cast<uint64_t>(&suspend_resume64))) { smp::restart(); sched::freeze_others(false); return false; }
    slog("[s3] flush");
    for (int i = 0; i < ahci::disk_count(); ++i) ahci::disk(i)->flush();      // дані на диск до сну
    slog("[s3] savedisp");
    gpu::before_sleep();                 // зовнішній монітор вимкнути, кадр 0 на екран, кільце GPU зупинити
    gm45::save_display();
    save_pci();
    const uint8_t mask1 = io::inb(0x21), mask2 = io::inb(0xA1);
    const uint8_t elcr1 = io::inb(0x4D0), elcr2 = io::inb(0x4D1);   // які IRQ "за рівнем" (SCI ACPI) — після сну скидається

    bool slept = false;
    if (uacpi_set_waking_vector(g_tramp, 0) != UACPI_STATUS_OK) g_problem = "cannot set the wake-up address";
    else if (uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S3) != UACPI_STATUS_OK) g_problem = "this computer does not support sleep (S3)";
    else {
    slog("[s3] S3");
        asm volatile("cli");
        if (suspend_save() == 0) {
            asm volatile("wbinvd" ::: "memory");      // кеш процесора — у пам'ять: він зникне
            uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S3);
            // Повернулися звідси — не заснули.
            g_problem = "the computer refused to sleep";
        } else {
            slept = true;                             // прокинулися через трамплін
        }
        // ---- Процесор ----
    slog("[s3] woke");
        cpu::load_gdt();
        cpu::load_idt();
        cpu::enable_fpu();
        if (slept) restore_pci();
        pic::init();
        io::outb(0x21, mask1);
        io::outb(0xA1, mask2);
        io::outb(0x4D0, elcr1);
        io::outb(0x4D1, elcr2);
        timer::init();
        uacpi_prepare_for_wake_from_sleep_state(UACPI_SLEEP_STATE_S3);
        keyboard::ignore_for_a_moment();             // байти, що лежать у контролері з часу сну, — не натискання
        asm volatile("sti");
        uacpi_wake_from_sleep_state(UACPI_SLEEP_STATE_S3);
    }

    if (slept) {
        // ---- Пристрої: усе, що вимикалось ----
    slog("[s3] devices");
        keyboard::reinit();
        mouse::init();
        vmm::setup_pat();                            // MSR PAT після сну скинуто на типове
        gm45::restore_display();
        gpu::after_wake();
        ahci::resume();
        cpufreq::init();
        hda::resume();
        usb::resume();
        sdhci::resume();
        wifi::resume_builtin();
        acpi::after_wake();
        ++g_count;
    }
    slog("[s3] restart");
    smp::restart();                                  // друге ядро — знову до роботи
    keyboard::ignore_for_a_moment();
    slog("[s3] unfreeze");
    sched::freeze_others(false);
    gui::desktop.flush_all();
    return slept;
}

} // namespace suspend
