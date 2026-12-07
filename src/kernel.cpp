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

void draw_title_bar(Framebuffer& fb) {
    constexpr uint64_t kBarH = 48;
    fb.gradient_rect(0, 0, fb.width(), kBarH, {255, 170, 60}, {200, 70, 40});

    const char* title = "ZORIA OS  v0.3";
    uint64_t x = 16;
    for (const char* p = title; *p; ++p, x += 24)
        fb.draw_char(x, 12, *p, {255, 255, 255}, {}, 3, true);

    // Кольорові квадрати праворуч — перевірка, що кольори не переплутані (R, G, B).
    const Color swatches[] = {{230, 40, 40}, {40, 200, 70}, {50, 110, 240}};
    for (int i = 0; i < 3; ++i)
        fb.fill_rect(fb.width() - 3 * 40 + i * 40 - 8, 10, 28, 28, swatches[i]);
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
    static Framebuffer fb(lfb->address, lfb->width, lfb->height, lfb->pitch);

    draw_title_bar(fb);
    console.init(&fb, 48, fb.width() >= 1024 ? 2 : 1);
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
