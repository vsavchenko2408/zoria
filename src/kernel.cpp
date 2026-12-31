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
#include "mouse.hpp"
#include "gm45.hpp"
#include "gui.hpp"
#include "apps.hpp"
#include "rtc.hpp"
#include "scheduler.hpp"
#include "tarfs.hpp"
#include "vfs.hpp"
#include "storage.hpp"
#include "installer.hpp"
#include "usb.hpp"
#include "net.hpp"
#include "hda.hpp"
#include "sdhci.hpp"
#include "wifi.hpp"
#include "capture.hpp"
#include "smp.hpp"
#include "version.hpp"
#include "acpi.hpp"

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

__attribute__((used, section(".limine_requests")))
volatile limine_module_request module_request = {
    .id = LIMINE_MODULE_REQUEST, .revision = 0, .response = nullptr,
    .internal_module_count = 0, .internal_modules = nullptr};

__attribute__((used, section(".limine_requests")))
volatile limine_kernel_file_request kernel_file_request = {
    .id = LIMINE_KERNEL_FILE_REQUEST, .revision = 0, .response = nullptr}; // сам файл ядра: для install

__attribute__((used, section(".limine_requests")))
volatile limine_rsdp_request rsdp_request = {
    .id = LIMINE_RSDP_REQUEST, .revision = 0, .response = nullptr};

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

volatile uint64_t g_acpi_rsdp_phys = 0;   // читає acpi_glue.cpp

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
    cpu::enable_fpu();    ok("FPU/SSE enabled");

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
    const bool have_mouse = mouse::init();
    if (have_mouse) ok(mouse::ps2_has_wheel() ? "PS/2 mouse / touchpad (wheel)" : "PS/2 mouse / touchpad");

    pic::unmask(0);       // таймер
    pic::unmask(1);       // клавіатура
    pic::unmask(12);      // миша
    cpu::enable_interrupts();
    ok("Interrupts enabled");

    // Рідна роздільна здатність через власний драйвер GM45 (якщо це SL500).
    bool native = false;
    if (gm45::detect()) {
        gm45::Mode m;
        if (gm45::switch_to_native(m) || gm45::current_native(m)) {
            screen = Framebuffer(m.address, m.width, m.height, m.pitch);
            sysinfo::set_screen(m.width, m.height, 32);
            native = true;
            // Пункт меню "safe video" (cmdline: nogpu) — без прискорення, як до v0.51.
            bool nogpu = false;
            if (kernel_file_request.response && kernel_file_request.response->kernel_file->cmdline) {
                const char* c = kernel_file_request.response->kernel_file->cmdline;
                for (const char* q = c; *q; ++q)
                    if ((q == c || q[-1] == ' ') && q[0] == 'n' && q[1] == 'o' && q[2] == 'g' && q[3] == 'p' && q[4] == 'u' && (q[5] == 0 || q[5] == ' ')) nogpu = true;
            }
            if (!nogpu) gpu::init(m);   // write-combining, подвійний буфер, блітер
        }
    }

    // Файли: initrd з пам'яті та FAT-розділи з дисків SATA.
    int initrd_files = -1;
    if (module_request.response && module_request.response->module_count > 0) {
        limine_file* f = module_request.response->modules[0];
        auto* tar = new TarFs(static_cast<const uint8_t*>(f->address), f->size);
        vfs::mount("initrd", tar);
        initrd_files = tar->file_count();
        if (kernel_file_request.response) {
            limine_file* k = kernel_file_request.response->kernel_file;
            installer::set_boot_files(k->address, k->size, f->address, f->size, k->cmdline);
        }
    }
    storage::init();

    // Віконна система: з цього моменту консоль живе у вікні "Terminal".
    apps::start_desktop(&screen);
    gpu::start_hotplug_thread();   // зовнішній монітор VGA: перевірка роз'єму кожні 3 с
    console.set_color({120, 220, 255});
    console.print("Zoria OS v" ZORIA_VERSION " - welcome!\n");
    console.set_color({220, 220, 220});
    console.print("Boot: memory, interrupts, keyboard, scheduler OK\n");
    console.print("Mouse: ").print(have_mouse ? "OK - drag windows by the title bar\n" : "not found\n");
    if (initrd_files >= 0) console.print("Files: /initrd (").dec(initrd_files).print(" entries), type 'disks' for SATA\n");
    console.print("Screen: ").dec(screen.width()).print('x').dec(screen.height())
           .print(native ? " (native, own GM45 driver)\n" : "\n");
    // Багатозадачність: цей код стає потоком "kernel" (робочий стіл),
    // оболонка отримує власний потік.
    sched::init();
    if (rsdp_request.response && rsdp_request.response->address) {
        // Залежно від версії протоколу Limine адреса може бути фізичною або в HHDM.
        uint64_t a = reinterpret_cast<uint64_t>(rsdp_request.response->address);
        if (a >= pmm::hhdm_offset()) a -= pmm::hhdm_offset();
        g_acpi_rsdp_phys = a;
    }
    acpi::start();   // ACPI (батарея, кнопка живлення) — у фоновому потоці
    usb::start();    // USB-миша — теж у фоновому потоці
    net::start();    // мережа: пошук карти, DHCP
    hda::start();    // звук (Intel HD Audio)
    sdhci::start();  // кардрідер SD
    wifi::start_builtin();   // вбудований Wi-Fi Intel 5100
    smp::start();    // друге ядро процесора (після ACPI)
    // Робочий стіл без терміналу; лише оновлення з флешки одразу показує термінал з ходом роботи.
    if (installer::update_requested()) {
        apps::open_terminal();
        sched::spawn("update", shell::boot_update_thread, nullptr, false);
    } else apps::run_autostart();
    gui::desktop.update();

    // Головний цикл: спимо (hlt), доки переривання не принесе натискання клавіші.
    uint64_t last_second = timer::ticks() / timer::kHz;
    for (;;) {
        mouse::Event e;
        while (mouse::get_event(e)) gui::desktop.on_mouse(e.dx, e.dy, e.buttons, e.wheel);

        if (const int hk = keyboard::take_hotkey()) capture::hotkey(hk);   // PrtSc, Win+Shift+3/4/5

        const uint64_t second = timer::ticks() / timer::kHz;
        if (second != last_second) {
            last_second = second;
            gui::desktop.on_second();
            capture::tick();
            sched::reap_dead();
            shell::reap_orphans();
        }

        gui::desktop.update();   // перемалювати лише те, що змінилось
        sched::sleep_ms(10);     // віддати процесор іншим потокам до наступного кадру
    }
}
