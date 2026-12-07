// "Клей" між uACPI і ядром Zoria: uACPI сам нічого не знає про наше залізо,
// пам'ять чи потоки, і просить ядро зробити це через функції uacpi_kernel_*.
// Опис кожної функції — у vendor/uacpi/include/uacpi/kernel_api.h.
#include <uacpi/kernel_api.h>
#include "io.hpp"
#include "pci.hpp"
#include "pmm.hpp"
#include "heap.hpp"
#include "timer.hpp"
#include "scheduler.hpp"
#include "serial.hpp"
#include "console.hpp"
#include "pic.hpp"
#include "lock.hpp"

extern volatile uint64_t g_acpi_rsdp_phys;   // задає kernel.cpp з відповіді Limine

namespace {

void serial_print(const char* s) { while (*s) serial::put(*s++); }

// ---- Черга відкладеної роботи (обробники подій ACPI виконуються в окремому потоці) ----
struct Work { uacpi_work_handler fn; uacpi_handle ctx; };
constexpr unsigned kWorkQueue = 64;
Work g_work[kWorkQueue];
volatile unsigned g_work_head = 0, g_work_tail = 0;
volatile bool g_work_running = false;
sched::Thread* g_worker = nullptr;

void worker_thread(void*) {
    for (;;) {
        Work w{};
        bool have = false;
        {
            IrqGuard g;
            if (g_work_tail != g_work_head) {
                w = g_work[g_work_tail];
                g_work_tail = (g_work_tail + 1) % kWorkQueue;
                have = true;
                g_work_running = true;
            }
        }
        if (have) { w.fn(w.ctx); g_work_running = false; continue; }
        sched::sleep_ms(10);
    }
}

struct Semaphore { volatile int64_t units; };

struct IrqBinding { uacpi_interrupt_handler fn; uacpi_handle ctx; uint8_t irq; };

bool irq_trampoline(void* ctx) {
    auto* b = static_cast<IrqBinding*>(ctx);
    return b->fn(b->ctx) == UACPI_INTERRUPT_HANDLED;
}

void sleep_or_wait(uint64_t ms) {
    if (sched::running()) sched::sleep_ms(ms);
    else timer::sleep_ms(ms);
}

} // namespace

extern "C" {

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr* out) {
    if (!g_acpi_rsdp_phys) return UACPI_STATUS_NOT_FOUND;
    *out = g_acpi_rsdp_phys;
    return UACPI_STATUS_OK;
}

// Фізична пам'ять у нас уже вся видна через HHDM (мінімум перші 4 ГБ).
void* uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len) {
    if (addr + len > 0x100000000ull) return UACPI_MAP_FAILED;
    return pmm::phys_to_virt<void>(addr);
}
void uacpi_kernel_unmap(void*, uacpi_size) {}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char* msg) {
    serial_print("[acpi] ");
    serial_print(msg);
    static int shown = 0;                      // у термінал — лише перші помилки, решта тільки в COM1
    if (level == UACPI_LOG_ERROR && shown < 6) {
        ++shown;
        console.set_color({255, 140, 120});
        console.print("[acpi] ").print(msg);
        if (shown == 6) console.print("[acpi] (further ACPI errors are hidden)\n");
        console.set_color({220, 220, 220});
    }
}

// ---- PCI (дескриптор — просто закодована адреса) ----
uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address a, uacpi_handle* out) {
    if (a.segment != 0) return UACPI_STATUS_UNIMPLEMENTED;
    *out = reinterpret_cast<uacpi_handle>(uint64_t(a.bus) << 16 | uint64_t(a.device) << 8 | a.function | (1ull << 32));
    return UACPI_STATUS_OK;
}
void uacpi_kernel_pci_device_close(uacpi_handle) {}

static void pci_decode(uacpi_handle h, uint8_t& bus, uint8_t& dev, uint8_t& fn) {
    const uint64_t v = reinterpret_cast<uint64_t>(h);
    bus = uint8_t(v >> 16); dev = uint8_t(v >> 8); fn = uint8_t(v);
}
static uint32_t pci_rd(uacpi_handle h, uacpi_size off) {
    uint8_t b, d, f; pci_decode(h, b, d, f);
    return pci::read32(b, d, f, uint8_t(off & ~3u));
}
static void pci_wr(uacpi_handle h, uacpi_size off, uint32_t v) {
    uint8_t b, d, f; pci_decode(h, b, d, f);
    pci::write32(b, d, f, uint8_t(off & ~3u), v);
}
uacpi_status uacpi_kernel_pci_read8(uacpi_handle h, uacpi_size off, uacpi_u8* v) { *v = uint8_t(pci_rd(h, off) >> ((off & 3) * 8)); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_read16(uacpi_handle h, uacpi_size off, uacpi_u16* v) { *v = uint16_t(pci_rd(h, off) >> ((off & 2) * 8)); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_read32(uacpi_handle h, uacpi_size off, uacpi_u32* v) { *v = pci_rd(h, off); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_pci_write8(uacpi_handle h, uacpi_size off, uacpi_u8 v) {
    const unsigned sh = (off & 3) * 8;
    pci_wr(h, off, (pci_rd(h, off) & ~(0xFFu << sh)) | (uint32_t(v) << sh));
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_pci_write16(uacpi_handle h, uacpi_size off, uacpi_u16 v) {
    const unsigned sh = (off & 2) * 8;
    pci_wr(h, off, (pci_rd(h, off) & ~(0xFFFFu << sh)) | (uint32_t(v) << sh));
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_pci_write32(uacpi_handle h, uacpi_size off, uacpi_u32 v) { pci_wr(h, off, v); return UACPI_STATUS_OK; }

// ---- Порти вводу/виводу (дескриптор — базовий номер порту) ----
uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size, uacpi_handle* out) {
    *out = reinterpret_cast<uacpi_handle>(base | (1ull << 32));
    return UACPI_STATUS_OK;
}
void uacpi_kernel_io_unmap(uacpi_handle) {}
static uint16_t port_of(uacpi_handle h, uacpi_size off) { return uint16_t(reinterpret_cast<uint64_t>(h) + off); }
uacpi_status uacpi_kernel_io_read8(uacpi_handle h, uacpi_size off, uacpi_u8* v)  { *v = io::inb(port_of(h, off)); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_read16(uacpi_handle h, uacpi_size off, uacpi_u16* v) { *v = io::inw(port_of(h, off)); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_read32(uacpi_handle h, uacpi_size off, uacpi_u32* v) { *v = io::inl(port_of(h, off)); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write8(uacpi_handle h, uacpi_size off, uacpi_u8 v)  { io::outb(port_of(h, off), v); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write16(uacpi_handle h, uacpi_size off, uacpi_u16 v) { io::outw(port_of(h, off), v); return UACPI_STATUS_OK; }
uacpi_status uacpi_kernel_io_write32(uacpi_handle h, uacpi_size off, uacpi_u32 v) { io::outl(port_of(h, off), v); return UACPI_STATUS_OK; }

// ---- Пам'ять ----
void* uacpi_kernel_alloc(uacpi_size size) { return heap::alloc(size); }
void uacpi_kernel_free(void* mem) { heap::free(mem); }

// ---- Час ----
uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) { return timer::ticks() * (1000000000ull / timer::kHz); }
void uacpi_kernel_stall(uacpi_u8 usec) {
    for (unsigned i = 0; i < usec; ++i) io::outb(0x80, 0);   // запис у порт 0x80 триває ~1 мкс
}
void uacpi_kernel_sleep(uacpi_u64 msec) { sleep_or_wait(msec); }

// ---- Синхронізація (один процесор: досить вимикати переривання) ----
uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial) {
    auto* s = new Semaphore{int64_t(initial)};
    return s;
}
void uacpi_kernel_free_semaphore(uacpi_handle h) { delete static_cast<Semaphore*>(h); }

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle h, uacpi_u16 timeout) {
    auto* s = static_cast<Semaphore*>(h);
    const uint64_t deadline = timer::ticks() + uint64_t(timeout) * timer::kHz / 1000 + 1;
    for (;;) {
        {
            IrqGuard g;
            if (s->units > 0) { s->units = s->units - 1; return UACPI_STATUS_OK; }
        }
        if (timeout == 0) return UACPI_STATUS_TIMEOUT;
        if (timeout != 0xFFFF && timer::ticks() >= deadline) return UACPI_STATUS_TIMEOUT;
        sleep_or_wait(1);
    }
}
void uacpi_kernel_signal_semaphore(uacpi_handle h) {
    IrqGuard g;
    auto* s = static_cast<Semaphore*>(h);
    s->units = s->units + 1;
}

uacpi_thread_id uacpi_kernel_get_thread_id(void) {
    sched::Thread* t = sched::current();
    return t ? reinterpret_cast<uacpi_thread_id>(t) : reinterpret_cast<uacpi_thread_id>(1);
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) {
    uint64_t flags;
    asm volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
    return flags;
}
void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state) {
    if (state & (1u << 9)) asm volatile("sti" : : : "memory");
}

uacpi_handle uacpi_kernel_create_spinlock(void) { return new uint8_t(0); }
void uacpi_kernel_free_spinlock(uacpi_handle h) { delete static_cast<uint8_t*>(h); }
uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle) { return uacpi_kernel_disable_interrupts(); }
void uacpi_kernel_unlock_spinlock(uacpi_handle, uacpi_cpu_flags f) { uacpi_kernel_restore_interrupts(f); }

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request*) { return UACPI_STATUS_OK; }

// ---- Переривання (SCI) ----
uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 irq, uacpi_interrupt_handler fn,
                                                    uacpi_handle ctx, uacpi_handle* out) {
    if (irq >= 16) return UACPI_STATUS_UNIMPLEMENTED;     // у нас поки лише 8259 PIC
    auto* b = new IrqBinding{fn, ctx, uint8_t(irq)};
    if (!pic::install(uint8_t(irq), irq_trampoline, b)) { delete b; return UACPI_STATUS_ALREADY_EXISTS; }
    *out = b;
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler, uacpi_handle h) {
    auto* b = static_cast<IrqBinding*>(h);
    pic::uninstall(b->irq);
    delete b;
    return UACPI_STATUS_OK;
}

// ---- Відкладена робота ----
uacpi_handle uacpi_kernel_create_work_item(void) { return reinterpret_cast<uacpi_handle>(1); }
void uacpi_kernel_free_work_item(uacpi_handle) {}

void uacpi_kernel_schedule_work(uacpi_work_type, uacpi_handle, uacpi_work_handler fn, uacpi_handle ctx) {
    IrqGuard g;
    if (!g_worker) g_worker = sched::spawn("acpi-work", worker_thread, nullptr, true);
    const unsigned next = (g_work_head + 1) % kWorkQueue;
    if (next == g_work_tail) return;                    // черга переповнена — подію пропускаємо
    g_work[g_work_head] = {fn, ctx};
    g_work_head = next;
}

uacpi_status uacpi_kernel_wait_for_work_completion(void) {
    while (g_work_tail != g_work_head || g_work_running) sleep_or_wait(5);
    return UACPI_STATUS_OK;
}

} // extern "C"
