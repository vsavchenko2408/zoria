#include "acpi.hpp"
#include <uacpi/uacpi.h>
#include <uacpi/event.h>
#include <uacpi/sleep.h>
#include <uacpi/utilities.h>
#include <uacpi/namespace.h>
#include <uacpi/opregion.h>
#include <uacpi/resources.h>
#include <uacpi/notify.h>
#include "io.hpp"
#include "cpufreq.hpp"
#include "power.hpp"
#include "timer.hpp"
#include "scheduler.hpp"
#include "console.hpp"
#include "lock.hpp"

namespace acpi {

namespace {

volatile bool g_ready = false;
const char* g_status = "starting";
char g_error[96];

constexpr int kMaxBatteries = 2;
uacpi_namespace_node* g_batteries[kMaxBatteries];
int g_battery_count = 0;
uacpi_namespace_node* g_ac = nullptr;

Battery g_info{};
volatile bool g_info_valid = false;
volatile bool g_power_button = false;

// =====================================================================================
// Embedded Controller (EC) — мікроконтролер ноутбука, що знає про батарею, зарядку,
// кнопки. AML-код BIOS читає його регістри через "регіон" EmbeddedControl, а ОС
// мусить надати драйвер. Протокол — розділ "Embedded Controller Interface" специфікації ACPI:
//   порт команд/стану (зазвичай 0x66) і порт даних (зазвичай 0x62);
//   стан: біт 0 OBF — є байт для читання, біт 1 IBF — контролер ще не забрав наш байт;
//   команда 0x80 — прочитати регістр, 0x81 — записати.
// =====================================================================================
uint16_t g_ec_data = 0x62, g_ec_cmd = 0x66;
uacpi_namespace_node* g_ec = nullptr;
bool g_ec_ok = false;

constexpr uint8_t EC_OBF = 0x01, EC_IBF = 0x02, EC_SCI_EVT = 0x20;
constexpr uint8_t EC_READ = 0x80, EC_WRITE = 0x81, EC_QUERY = 0x84;
volatile bool g_ec_event = false;   // EC сигналізував подію (через GPE)
volatile bool g_refresh_now = false;
Stats g_stats{};                    // лічильники для команди "battery" (діагностика навантаження)

bool ec_wait(uint8_t mask, bool set) {
    for (int i = 0; i < 100000; ++i) {                   // ~100 мс з урахуванням затримки порту
        if (((io::inb(g_ec_cmd) & mask) != 0) == set) return true;
        io::outb(0x80, 0);
    }
    ++g_stats.ec_timeouts;
    return false;
}

bool ec_read(uint8_t reg, uint8_t& value) {
    IrqGuard g;                                          // одна транзакція — без втручання інших потоків
    ++g_stats.ec_reads;
    if (!ec_wait(EC_IBF, false)) return false;
    io::outb(g_ec_cmd, EC_READ);
    if (!ec_wait(EC_IBF, false)) return false;
    io::outb(g_ec_data, reg);
    if (!ec_wait(EC_OBF, true)) return false;
    value = io::inb(g_ec_data);
    return true;
}

bool ec_write(uint8_t reg, uint8_t value) {
    IrqGuard g;
    ++g_stats.ec_writes;
    if (!ec_wait(EC_IBF, false)) return false;
    io::outb(g_ec_cmd, EC_WRITE);
    if (!ec_wait(EC_IBF, false)) return false;
    io::outb(g_ec_data, reg);
    if (!ec_wait(EC_IBF, false)) return false;
    io::outb(g_ec_data, value);
    return ec_wait(EC_IBF, false);
}

// Запитати в EC номер події (команда 0x84). 0 — подій немає.
uint8_t ec_query() {
    IrqGuard g;
    if (!(io::inb(g_ec_cmd) & EC_SCI_EVT)) return 0;
    if (!ec_wait(EC_IBF, false)) return 0;
    io::outb(g_ec_cmd, EC_QUERY);
    if (!ec_wait(EC_OBF, true)) return 0;
    return io::inb(g_ec_data);
}

// Обробити всі події EC: для події 0x1A викликати метод BIOS "_Q1A" тощо.
// Саме ці методи оновлюють у BIOS "адаптер вставлено", "заряджається" і т.д.
void process_ec_events() {
    for (int guard = 0; guard < 16; ++guard) {
        const uint8_t q = ec_query();
        if (!q) break;
        constexpr char hex[] = "0123456789ABCDEF";
        const char method[5] = {'_', 'Q', hex[q >> 4], hex[q & 0xF], '\0'};
        ++g_stats.events;
        uacpi_eval(g_ec, method, nullptr, nullptr);   // якщо такого методу немає — нічого страшного
        g_refresh_now = true;
    }
}

uacpi_interrupt_ret ec_gpe(uacpi_handle, uacpi_namespace_node*, uacpi_u16) {
    g_ec_event = true;      // у перериванні лише ставимо прапорець; обробка — у потоці ACPI
    return UACPI_INTERRUPT_HANDLED | UACPI_GPE_REENABLE;
}

uacpi_status ec_handler(uacpi_region_op op, uacpi_handle op_data) {
    if (op == UACPI_REGION_OP_ATTACH || op == UACPI_REGION_OP_DETACH) return UACPI_STATUS_OK;
    if (op != UACPI_REGION_OP_READ && op != UACPI_REGION_OP_WRITE) return UACPI_STATUS_INVALID_ARGUMENT;
    auto* rw = static_cast<uacpi_region_rw_data*>(op_data);
    if (op == UACPI_REGION_OP_READ) {
        rw->value = 0;
        for (unsigned i = 0; i < rw->byte_width; ++i) {  // багатобайтові поля — побайтно, little-endian
            uint8_t b;
            if (!ec_read(uint8_t(rw->offset + i), b)) return UACPI_STATUS_HARDWARE_TIMEOUT;
            rw->value |= uint64_t(b) << (8 * i);
        }
    } else {
        for (unsigned i = 0; i < rw->byte_width; ++i)
            if (!ec_write(uint8_t(rw->offset + i), uint8_t(rw->value >> (8 * i)))) return UACPI_STATUS_HARDWARE_TIMEOUT;
    }
    return UACPI_STATUS_OK;
}

// Знайти EC (PNP0C09), взяти його порти з _CRS і встановити обробник.
void setup_ec() {
    uacpi_find_devices("PNP0C09", [](void*, uacpi_namespace_node* n, uacpi_u32) {
        if (!g_ec) g_ec = n;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }, nullptr);
    if (!g_ec) return;
    int io_index = 0;
    uacpi_for_each_device_resource(g_ec, "_CRS", [](void* user, uacpi_resource* r) {
        int& idx = *static_cast<int*>(user);
        uint16_t port = 0;
        if (r->type == UACPI_RESOURCE_TYPE_IO) port = r->io.minimum;
        else if (r->type == UACPI_RESOURCE_TYPE_FIXED_IO) port = r->fixed_io.address;
        else return UACPI_ITERATION_DECISION_CONTINUE;
        if (idx == 0) g_ec_data = port; else if (idx == 1) g_ec_cmd = port;  // порядок за специфікацією: дані, потім команди
        ++idx;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }, &io_index);
    g_ec_ok = uacpi_install_address_space_handler(g_ec, UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER,
                                                  ec_handler, nullptr) == UACPI_STATUS_OK;
}

// Події EC приходять через GPE, номер якого вказано в об'єкті _GPE пристрою EC.
void setup_ec_events() {
    if (!g_ec_ok) return;
    uacpi_u64 gpe = 0;
    if (uacpi_eval_simple_integer(g_ec, "_GPE", &gpe) != UACPI_STATUS_OK) return;
    if (uacpi_install_gpe_handler(nullptr, uacpi_u16(gpe), UACPI_GPE_TRIGGERING_EDGE, ec_gpe, nullptr) == UACPI_STATUS_OK)
        uacpi_enable_gpe(nullptr, uacpi_u16(gpe));
}

void set_error(const char* what, uacpi_status st) {
    const char* s = uacpi_status_to_string(st);
    int n = 0;
    for (const char* p = what; *p && n < 60; ++p) g_error[n++] = *p;
    g_error[n++] = ':'; g_error[n++] = ' ';
    for (const char* p = s; *p && n < 94; ++p) g_error[n++] = *p;
    g_error[n] = '\0';
    g_status = g_error;
}

uint64_t pkg_int(uacpi_object_array& a, uacpi_size i) {
    uacpi_u64 v = 0;
    if (i < a.count) uacpi_object_get_integer(a.objects[i], &v);
    return v;
}

// Прочитати стан батареї: _BST (поточний стан) + _BIF або _BIX (ємність).
// Ємність (_BIX/_BIF) майже не змінюється, а на Lenovo її читання дуже повільне (багато звертань до EC),
// тож читаємо її рідко: на старті, раз на 2 хвилини і коли батарею вставили/вийняли.
uint64_t g_cap_unit = 0, g_cap_full = 0, g_cap_design = 0;
uint64_t g_cap_tick = 0;
bool g_cap_valid = false;

bool read_capacity(uacpi_namespace_node* node, uint64_t& unit, uint64_t& full) {
    uacpi_object* obj = nullptr;
    uacpi_object_array a;
    const uint64_t t0 = timer::ticks();
    ++g_stats.capacity_reads;
    if (uacpi_eval_simple_package(node, "_BIX", &obj) == UACPI_STATUS_OK && uacpi_object_get_package(obj, &a) == UACPI_STATUS_OK) {
        unit = pkg_int(a, 1); full = pkg_int(a, 3);           // у _BIX на початку ще поле "revision"
        g_cap_design = pkg_int(a, 2);
        if (!full || full == 0xFFFFFFFF) full = pkg_int(a, 2);
    } else {
        if (obj) { uacpi_object_unref(obj); obj = nullptr; }
        if (uacpi_eval_simple_package(node, "_BIF", &obj) != UACPI_STATUS_OK || uacpi_object_get_package(obj, &a) != UACPI_STATUS_OK) {
            if (obj) uacpi_object_unref(obj);
            return false;
        }
        unit = pkg_int(a, 0); full = pkg_int(a, 2);           // last full charge capacity
        g_cap_design = pkg_int(a, 1);
        if (!full || full == 0xFFFFFFFF) full = pkg_int(a, 1); // design capacity
    }
    uacpi_object_unref(obj);
    g_stats.last_capacity_ms = uint32_t((timer::ticks() - t0) * 1000 / timer::kHz);
    return true;
}

bool read_battery(uacpi_namespace_node* node, Battery& b) {
    uacpi_u64 sta = 0x1F;
    if (uacpi_eval_simple_integer(node, "_STA", &sta) == UACPI_STATUS_OK && !(sta & 0x10)) {  // біт 4: батарея вставлена
        g_cap_valid = false;
        return false;
    }
    if (!g_cap_valid || timer::ticks() - g_cap_tick > 120 * timer::kHz) {
        if (!read_capacity(node, g_cap_unit, g_cap_full)) return false;
        g_cap_valid = true;
        g_cap_tick = timer::ticks();
    }
    const uint64_t unit = g_cap_unit, full = g_cap_full;

    uacpi_object* obj = nullptr;
    uacpi_object_array a;

    if (uacpi_eval_simple_package(node, "_BST", &obj) != UACPI_STATUS_OK || uacpi_object_get_package(obj, &a) != UACPI_STATUS_OK) {
        if (obj) uacpi_object_unref(obj);
        return false;
    }
    const uint64_t state = pkg_int(a, 0), rate = pkg_int(a, 1), remaining = pkg_int(a, 2);
    uacpi_object_unref(obj);

    b.present = true;
    b.discharging = state & 1;
    b.charging = state & 2;
    b.critical = state & 4;
    b.units_mw = unit == 0;
    b.full = uint32_t(full);
    b.design = (g_cap_design && g_cap_design != 0xFFFFFFFF) ? uint32_t(g_cap_design) : 0;
    b.remaining = remaining == 0xFFFFFFFF ? 0 : uint32_t(remaining);
    b.rate = rate == 0xFFFFFFFF ? 0 : uint32_t(rate);
    b.percent = full && full != 0xFFFFFFFF ? unsigned(b.remaining * 100ull / full) : 0;
    if (b.percent > 100) b.percent = 100;
    b.minutes_left = (b.discharging && b.rate) ? unsigned(uint64_t(b.remaining) * 60 / b.rate) : 0;
    return true;
}

void refresh() {
    const uint64_t t0 = timer::ticks();
    ++g_stats.refreshes;
    Battery b{};
    bool ok = false;
    for (int i = 0; i < g_battery_count && !ok; ++i) ok = read_battery(g_batteries[i], b);
#ifdef ZORIA_FAKE_BATTERY   // лише для перевірки інтерфейсу в QEMU, де батареї немає
    if (!ok) { b = {true, false, true, false, false, 73, 31000, 42000, 9500, 60000, true, 195}; ok = true; }
#endif
    uacpi_u64 psr = 0;
    if (g_ac && uacpi_eval_simple_integer(g_ac, "_PSR", &psr) == UACPI_STATUS_OK) b.on_ac = psr != 0;
    g_stats.last_refresh_ms = uint32_t((timer::ticks() - t0) * 1000 / timer::kHz);
    IrqGuard g;
    g_info = b;
    g_info_valid = ok;
}

// ---- Яскравість через ACPI: метод _BCM пристрою екрана, рівні — у _BCL ----------------
// На SL500 _BCM передає рівень контролеру EC. Клавіші Fn+Home/End BIOS лише повідомляє
// системі (Notify 0x86 "яскравіше" / 0x87 "темніше", специфікація ACPI, додаток B) —
// змінити яскравість має сама ОС.
uacpi_namespace_node* g_lcd = nullptr;
uint64_t g_bcl[32];          // рівні за зростанням, без повторів
int g_bcl_count = 0;
volatile int g_bcl_current = -1;
uacpi_status g_bcm_status = UACPI_STATUS_OK;
volatile uint64_t g_notify_count = 0, g_notify_last = 0;

bool set_level(int i) {
    if (!g_lcd || i < 0 || i >= g_bcl_count) return false;
    uacpi_object* arg = uacpi_object_create_integer(g_bcl[i]);
    if (!arg) return false;
    uacpi_object_array args{&arg, 1};
    g_bcm_status = uacpi_eval(g_lcd, "_BCM", &args, nullptr);
    uacpi_object_unref(arg);
    if (g_bcm_status != UACPI_STATUS_OK) return false;
    g_bcl_current = i;
    return true;
}

int nearest_level(uint64_t value) {
    int best = 0;
    for (int i = 1; i < g_bcl_count; ++i) {
        const uint64_t d = g_bcl[i] > value ? g_bcl[i] - value : value - g_bcl[i];
        const uint64_t bd = g_bcl[best] > value ? g_bcl[best] - value : value - g_bcl[best];
        if (d < bd) best = i;
    }
    return best;
}

int current_level() {
    if (g_bcl_current >= 0) return g_bcl_current;
    uacpi_u64 cur = 0;
    // Спитати BIOS один раз (_BQC читає EC), далі рахуємо самі.
    if (uacpi_eval_simple_integer(g_lcd, "_BQC", &cur) == UACPI_STATUS_OK) g_bcl_current = nearest_level(cur);
    else g_bcl_current = g_bcl_count - 1;       // невідомо — вважаємо, що на максимумі
    return g_bcl_current;
}

uacpi_status backlight_notify(uacpi_handle, uacpi_namespace_node*, uacpi_u64 value) {
    g_notify_count = g_notify_count + 1;
    g_notify_last = value;
    if (!g_bcl_count) return UACPI_STATUS_OK;
    const int cur = current_level();
    if (value == 0x86 && cur + 1 < g_bcl_count) set_level(cur + 1);
    if (value == 0x87 && cur > 0) set_level(cur - 1);
    return UACPI_STATUS_OK;
}

// ---- Fn-клавіші через ATK (ThinkPad SL; так само у старих ASUS) ----
void (*g_hotkey_fn)(uint32_t) = nullptr;
uacpi_namespace_node* g_atk = nullptr;
const char* g_atk_hid = nullptr;
bool g_atk_init = false;
volatile uint32_t g_hk_count = 0, g_hk_last = 0;

uacpi_status atk_notify(uacpi_handle, uacpi_namespace_node*, uacpi_u64 value) {
    g_hk_count = g_hk_count + 1;
    g_hk_last = uint32_t(value);
    if (g_hotkey_fn) g_hotkey_fn(uint32_t(value));
    return UACPI_STATUS_OK;
}

void find_atk() {
    static const char* const ids[] = {"ATK0101", "ATK0100"};
    for (const char* id : ids) {
        if (g_atk) break;
        uacpi_find_devices(id, [](void* ctx, uacpi_namespace_node* n, uacpi_u32) {
            if (!g_atk) { g_atk = n; g_atk_hid = static_cast<const char*>(ctx); }
            return UACPI_ITERATION_DECISION_CONTINUE;
        }, const_cast<char*>(id));
    }
    if (!g_atk) return;
    uacpi_install_notify_handler(g_atk, atk_notify, nullptr);
    // INIT(0) вмикає надсилання клавіш (так робить asus-laptop у Linux); у старих прошивках — без аргументу.
    uacpi_object* arg = uacpi_object_create_integer(0);
    if (arg) {
        uacpi_object_array args{&arg, 1};
        g_atk_init = uacpi_eval(g_atk, "INIT", &args, nullptr) == UACPI_STATUS_OK;
        uacpi_object_unref(arg);
    }
    if (!g_atk_init) g_atk_init = uacpi_eval(g_atk, "INIT", nullptr, nullptr) == UACPI_STATUS_OK;
}

void find_backlight() {
    uacpi_namespace_for_each_child(uacpi_namespace_root(), [](void*, uacpi_namespace_node* n, uacpi_u32) {
        const uacpi_object_name name = uacpi_namespace_node_name(n);
        if (g_lcd || name.text[0] != '_' || name.text[1] != 'B' || name.text[2] != 'C' || name.text[3] != 'M')
            return UACPI_ITERATION_DECISION_CONTINUE;
        uacpi_namespace_node* dev = uacpi_namespace_node_parent(n);
        uacpi_object* obj = nullptr;
        uacpi_object_array a;
        if (uacpi_eval_simple_package(dev, "_BCL", &obj) == UACPI_STATUS_OK &&
            uacpi_object_get_package(obj, &a) == UACPI_STATUS_OK && a.count > 2) {
            // Перші два числа — рівні "від мережі" і "від батареї", далі — усі рівні.
            // Порядок у BIOS буває довільним (баг kernel.org 12037 саме про це) — сортуємо.
            for (uacpi_size i = 2; i < a.count && g_bcl_count < 32; ++i) {
                const uint64_t v = pkg_int(a, i);
                int k = g_bcl_count;
                bool dup = false;
                for (int j = 0; j < g_bcl_count; ++j) if (g_bcl[j] == v) dup = true;
                if (dup) continue;
                while (k > 0 && g_bcl[k - 1] > v) { g_bcl[k] = g_bcl[k - 1]; --k; }
                g_bcl[k] = v;
                ++g_bcl_count;
            }
            g_lcd = dev;
        }
        if (obj) uacpi_object_unref(obj);
        return UACPI_ITERATION_DECISION_CONTINUE;
    }, nullptr, UACPI_OBJECT_METHOD_BIT, UACPI_MAX_DEPTH_ANY, nullptr);
    if (!g_lcd) return;

    // Сповіщення про клавіші приходять на екран (LCD) або на відеокарту — слухаємо обидва.
    uacpi_namespace_node* vga = uacpi_namespace_node_parent(g_lcd);
    uacpi_install_notify_handler(g_lcd, backlight_notify, nullptr);
    if (vga) {
        uacpi_install_notify_handler(vga, backlight_notify, nullptr);
        // _DOS(0): ОС сама керує яскравістю за клавішами (як робить Linux за замовчуванням).
        uacpi_object* arg = uacpi_object_create_integer(0);
        if (arg) {
            uacpi_object_array args{&arg, 1};
            uacpi_eval(vga, "_DOS", &args, nullptr);
            uacpi_object_unref(arg);
        }
    }
}

uacpi_interrupt_ret power_button(uacpi_handle) {
    g_power_button = true;              // вимикаємо не тут (це переривання), а в потоці ACPI
    return UACPI_INTERRUPT_HANDLED;
}

void acpi_thread(void*) {
    uacpi_status st = uacpi_initialize(0);
    if (st != UACPI_STATUS_OK) { set_error("init", st); return; }
    st = uacpi_namespace_load();
    if (st != UACPI_STATUS_OK) { set_error("namespace load", st); return; }
    setup_ec();   // до ініціалізації: методи _INI і _REG уже можуть звертатися до EC
    st = uacpi_namespace_initialize();
    if (st != UACPI_STATUS_OK) { set_error("namespace init", st); return; }
    setup_ec_events();
    st = uacpi_finalize_gpe_initialization();
    if (st != UACPI_STATUS_OK) { set_error("GPE init", st); return; }
    uacpi_install_fixed_event_handler(UACPI_FIXED_EVENT_POWER_BUTTON, power_button, nullptr);

    // Пристрої за "ідентифікаторами PnP": PNP0C0A — батарея, ACPI0003 — адаптер живлення.
    uacpi_find_devices("PNP0C0A", [](void*, uacpi_namespace_node* n, uacpi_u32) {
        if (g_battery_count < kMaxBatteries) g_batteries[g_battery_count++] = n;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }, nullptr);
    uacpi_find_devices("ACPI0003", [](void*, uacpi_namespace_node* n, uacpi_u32) {
        if (!g_ac) g_ac = n;
        return UACPI_ITERATION_DECISION_CONTINUE;
    }, nullptr);

    cpufreq::init();   // таблиця частот процесора (_PDC + _PSS)
    find_backlight();
    find_atk();

    g_status = "ready";
    g_ready = true;
    uint64_t last_refresh = 0;
    for (unsigned tick = 0;; ++tick) {
        // Події EC: за сигналом GPE, а також перевіряємо біт SCI_EVT на випадок, якщо GPE не спрацював.
        if (g_ec_ok && (g_ec_event || (io::inb(g_ec_cmd) & EC_SCI_EVT))) {
            g_ec_event = false;
            process_ec_events();
        }
        // Раз на 5 с або після події, але не частіше ніж раз на секунду:
        // деякі EC шлють події дуже часто, а читання батареї не безкоштовне.
        const uint64_t now = timer::ticks();
        if (tick % 50 == 0 || (g_refresh_now && now - last_refresh >= timer::kHz)) {
            g_refresh_now = false;
            last_refresh = now;
            refresh();
        }
        if (tick % 10 == 0) cpufreq::tick(unsigned(100 - sched::idle_percent()));   // раз на секунду
        power::poll(g_info_valid && !g_info.on_ac);
        if (g_power_button) {
            console.print("\nPower button pressed - shutting down...\n");
            console.flush();
            sched::sleep_ms(500);
            poweroff();
        }
        sched::sleep_ms(100);
    }
}

} // namespace

void start() { sched::spawn("acpi", acpi_thread, nullptr, false); }
bool ready() { return g_ready; }
const char* status() { return g_status; }

bool battery(Battery& out) {
    IrqGuard g;
    out = g_info;
    return g_info_valid;
}

void poweroff() {
    if (g_ready) {
        uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5);
        asm volatile("cli");
        uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S5);
    }
    console.print("Power off failed: ").print(g_status).print(". You can turn the computer off now.\n");
    console.flush();
    for (;;) asm volatile("cli; hlt");
}

Stats stats() { return g_stats; }

int backlight_levels() { return g_lcd ? g_bcl_count : 0; }

bool set_backlight_percent(unsigned percent) {
    if (!g_ready || !g_lcd || !g_bcl_count) return false;
    const uint64_t lo = g_bcl[0], hi = g_bcl[g_bcl_count - 1];
    return set_level(nearest_level(lo + (hi - lo) * percent / 100));
}

unsigned backlight_percent() {
    if (!g_lcd || !g_bcl_count) return 0;
    const uint64_t lo = g_bcl[0], hi = g_bcl[g_bcl_count - 1];
    const uint64_t cur = g_bcl[current_level()];
    return hi > lo ? unsigned((cur - lo) * 100 / (hi - lo)) : 100;
}

void print_backlight_levels() {
    if (!g_lcd) { console.print("No ACPI backlight (_BCL/_BCM).\n"); return; }
    console.print("_BCL levels:");
    for (int i = 0; i < g_bcl_count; ++i) {
        console.print(' ');
        if (i == g_bcl_current) console.print('[');
        console.dec(g_bcl[i]);
        if (i == g_bcl_current) console.print(']');
    }
    uacpi_u64 bqc = 0;
    const bool have_bqc = uacpi_eval_simple_integer(g_lcd, "_BQC", &bqc) == UACPI_STATUS_OK;
    console.print("\n_BQC: ");
    if (have_bqc) console.dec(bqc); else console.print("none");
    console.print("  last _BCM: ").print(uacpi_status_to_string(g_bcm_status))
           .print("\nbrightness key events: ").dec(g_notify_count);
    if (g_notify_count) console.print(" (last 0x").hex(g_notify_last, 2).print(')');
    console.print('\n');
}

bool ec_info(uint16_t& data_port, uint16_t& cmd_port) {
    data_port = g_ec_data;
    cmd_port = g_ec_cmd;
    return g_ec_ok;
}

bool reboot() {
    return g_ready && uacpi_reboot() == UACPI_STATUS_OK;
}

void set_hotkey_handler(void (*fn)(uint32_t)) { g_hotkey_fn = fn; }
HotkeyInfo hotkey_info() { return HotkeyInfo{g_atk != nullptr, g_atk_hid, g_atk_init, g_hk_count, g_hk_last}; }

} // namespace acpi
