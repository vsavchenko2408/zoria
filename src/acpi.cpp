#include "acpi.hpp"
#include <uacpi/uacpi.h>
#include <uacpi/event.h>
#include <uacpi/sleep.h>
#include <uacpi/utilities.h>
#include <uacpi/namespace.h>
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
bool read_battery(uacpi_namespace_node* node, Battery& b) {
    uacpi_u64 sta = 0x1F;
    if (uacpi_eval_simple_integer(node, "_STA", &sta) == UACPI_STATUS_OK && !(sta & 0x10)) return false; // біт 4: батарея вставлена

    uacpi_object* obj = nullptr;
    uacpi_object_array a;
    uint64_t unit = 0, full = 0;
    if (uacpi_eval_simple_package(node, "_BIX", &obj) == UACPI_STATUS_OK && uacpi_object_get_package(obj, &a) == UACPI_STATUS_OK) {
        unit = pkg_int(a, 1); full = pkg_int(a, 3);           // у _BIX на початку ще поле "revision"
        if (!full || full == 0xFFFFFFFF) full = pkg_int(a, 2);
    } else {
        if (obj) { uacpi_object_unref(obj); obj = nullptr; }
        if (uacpi_eval_simple_package(node, "_BIF", &obj) != UACPI_STATUS_OK || uacpi_object_get_package(obj, &a) != UACPI_STATUS_OK) {
            if (obj) uacpi_object_unref(obj);
            return false;
        }
        unit = pkg_int(a, 0); full = pkg_int(a, 2);           // last full charge capacity
        if (!full || full == 0xFFFFFFFF) full = pkg_int(a, 1); // design capacity
    }
    uacpi_object_unref(obj);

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
    b.remaining = remaining == 0xFFFFFFFF ? 0 : uint32_t(remaining);
    b.rate = rate == 0xFFFFFFFF ? 0 : uint32_t(rate);
    b.percent = full && full != 0xFFFFFFFF ? unsigned(b.remaining * 100ull / full) : 0;
    if (b.percent > 100) b.percent = 100;
    b.minutes_left = (b.discharging && b.rate) ? unsigned(uint64_t(b.remaining) * 60 / b.rate) : 0;
    return true;
}

void refresh() {
    Battery b{};
    bool ok = false;
    for (int i = 0; i < g_battery_count && !ok; ++i) ok = read_battery(g_batteries[i], b);
#ifdef ZORIA_FAKE_BATTERY   // лише для перевірки інтерфейсу в QEMU, де батареї немає
    if (!ok) { b = {true, false, true, false, false, 73, 31000, 42000, 9500, true, 195}; ok = true; }
#endif
    uacpi_u64 psr = 0;
    if (g_ac && uacpi_eval_simple_integer(g_ac, "_PSR", &psr) == UACPI_STATUS_OK) b.on_ac = psr != 0;
    IrqGuard g;
    g_info = b;
    g_info_valid = ok;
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
    st = uacpi_namespace_initialize();
    if (st != UACPI_STATUS_OK) { set_error("namespace init", st); return; }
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

    g_status = "ready";
    g_ready = true;
    for (unsigned tick = 0;; ++tick) {
        if (tick % 50 == 0) refresh();     // раз на 5 секунд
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

bool reboot() {
    return g_ready && uacpi_reboot() == UACPI_STATUS_OK;
}

} // namespace acpi
