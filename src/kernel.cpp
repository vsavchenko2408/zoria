// Zoria OS — точка входу ядра.
// Завантажувач Limine переводить процесор у 64-бітний режим, вмикає графіку
// і передає керування функції kmain(). Далі все робимо самі.
#include <stdint.h>
#include <stddef.h>
#include "limine.h"
#include "io.hpp"
#include "serial.hpp"
#include "framebuffer.hpp"
#include "console.hpp"
#include "pci.hpp"
#include "cpu.hpp"
#include "pic.hpp"
#include "timer.hpp"
#include "keyboard.hpp"
#include "shell.hpp"
#include "sysinfo.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "heap.hpp"
#include "screen.hpp"

// ---- Запити до завантажувача ------------------------------------------------
// Limine знаходить ці структури у бінарнику ядра і заповнює поле response.
namespace {

__attribute__((used, section(".limine_requests")))
volatile LIMINE_BASE_REVISION(3);

__attribute__((used, section(".limine_requests")))
volatile limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST, .revision = 1, .response = nullptr}; // rev 1: ще й список режимів

__attribute__((used, section(".limine_requests")))
volatile limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_kernel_address_request kernel_address_request = {
    .id = LIMINE_KERNEL_ADDRESS_REQUEST, .revision = 0, .response = nullptr};

__attribute__((used, section(".limine_requests_start")))
volatile LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
volatile LIMINE_REQUESTS_END_MARKER;

// ---- Допоміжне ----------------------------------------------------------------

uint64_t usable_memory_bytes() {
    auto* resp = memmap_request.response;
    if (!resp) return 0;
    uint64_t total = 0;
    for (uint64_t i = 0; i < resp->entry_count; ++i)
        if (resp->entries[i]->type == LIMINE_MEMMAP_USABLE) total += resp->entries[i]->length;
    return total;
}

// Глобальні конструктори C++ (якщо колись з'являться) — викликаємо вручну.
extern "C" void (*__init_array_start[])();
extern "C" void (*__init_array_end[])();

void run_global_constructors() {
    for (auto* fn = __init_array_start; fn != __init_array_end; ++fn) (*fn)();
}

} // namespace

// ---- Точка входу ----------------------------------------------------------------
extern "C" [[noreturn]] void kmain() {
    serial::init();
    run_global_constructors();

    if (!LIMINE_BASE_REVISION_SUPPORTED) io::halt_forever();

    auto* fb_resp = framebuffer_request.response;
    if (!fb_resp || fb_resp->framebuffer_count < 1) io::halt_forever();

    limine_framebuffer* lfb = fb_resp->framebuffers[0];
    screen_reset(lfb->address, lfb->width, lfb->height, lfb->pitch);
    sysinfo::set_memory(usable_memory_bytes());
    sysinfo::set_screen(lfb->width, lfb->height, lfb->bpp);
    sysinfo::set_video_modes(lfb->mode_count, lfb->modes);

    auto ok = [](const char* what) {
        console.set_color({90, 220, 120});
        console.print("[ OK ] ");
        console.set_color({220, 220, 220});
        console.print(what).print('\n');
    };

    cpu::load_gdt();      ok("GDT: kernel segments loaded");
    cpu::load_idt();      ok("IDT: 32 exception + 16 IRQ handlers");

    if (!hhdm_request.response || !kernel_address_request.response || !memmap_request.response) {
        console.print("Bootloader did not provide memory info. Halted.\n");
        io::halt_forever();
    }
    pmm::init(memmap_request.response, hhdm_request.response->offset);
    ok("PMM: physical page bitmap");
    vmm::init(memmap_request.response, {kernel_address_request.response->physical_base,
                                        kernel_address_request.response->virtual_base});
    ok(vmm::nx_supported() ? "VMM: own page tables, NX enabled" : "VMM: own page tables (no NX)");
    heap::init();         ok("Heap: new/delete work");
    pic::init();          ok("PIC 8259: IRQs remapped to vectors 32-47");
    timer::init();        ok("PIT timer: 100 Hz");
    keyboard::init();     ok("PS/2 keyboard");

    pic::unmask(0);       // таймер
    pic::unmask(1);       // клавіатура
    cpu::enable_interrupts();
    ok("Interrupts enabled");
    console.print("\n");

    sysinfo::print();
    console.print("\n");
    shell::start();

    // Головний цикл: спимо (hlt), доки переривання не принесе натискання клавіші.
    for (;;) {
        int key;
        while ((key = keyboard::get_char()) >= 0) shell::on_key(key);
        asm volatile("hlt");
    }
}
