#include "power.hpp"
#include "timer.hpp"
#include "gm45.hpp"
#include "acpi.hpp"

namespace power {

namespace {
volatile uint64_t g_last_input = 0;
bool g_dimmed = false;
unsigned g_user = 0;          // яскравість, яку вибрав користувач (0 — ще не знаємо)

unsigned get_raw(Backlight m) {
    switch (m) {
        case Backlight::Pwm:  return gm45::backlight_percent();
        case Backlight::Acpi: return acpi::backlight_percent();
        case Backlight::Lbpc: return gm45::lbpc() * 100u / 255u;
        default: return 0;
    }
}

bool set_raw(Backlight m, unsigned percent) {
    if (percent > 100) percent = 100;
    if (percent < 5) percent = 5;              // зовсім темний екран легко сплутати з вимкненим
    switch (m) {
        case Backlight::Pwm:  gm45::set_backlight_percent(percent, true); return true;
        case Backlight::Acpi: return acpi::set_backlight_percent(percent);
        case Backlight::Lbpc: gm45::set_lbpc(uint8_t(percent * 255 / 100)); return true;
        default: return false;
    }
}
}

Backlight backlight_method() {
    if (gm45::backlight_available()) return Backlight::Pwm;
    if (acpi::backlight_levels() > 0) return Backlight::Acpi;
    if (gm45::lbpc() != 0) return Backlight::Lbpc;
    return Backlight::None;
}

const char* backlight_method_name() {
    switch (backlight_method()) {
        case Backlight::Pwm:  return "GM45 PWM";
        case Backlight::Acpi: return "ACPI _BCM";
        case Backlight::Lbpc: return "GM45 LBPC";
        default: return "none";
    }
}

// Поточна яскравість. На SL500 регістр ШІМ до першої зміни показує 0 (BIOS тримає яскравість
// в іншому місці), тож тоді питаємо ACPI (_BQC) або байт LBPC.
unsigned brightness() {
    const unsigned v = get_raw(backlight_method());
    if (v) return v;
    if (g_user) return g_user;
    if (acpi::backlight_levels() > 0) { const unsigned a = acpi::backlight_percent(); if (a) return a; }
    const unsigned l = gm45::lbpc();
    if (l) return l * 100u / 255u;
    return 100;                                // невідомо: BIOS зазвичай вмикає на повну
}

bool set_brightness(unsigned percent) {
    const bool ok = set_raw(backlight_method(), percent);
    if (ok) { g_user = percent < 5 ? 5 : percent > 100 ? 100 : percent; g_dimmed = false; }
    return ok;
}

void note_input() { g_last_input = timer::ticks(); }

uint64_t idle_seconds() { return (timer::ticks() - g_last_input) / timer::kHz; }

bool dimmed() { return g_dimmed; }

namespace { bool g_dim_enabled = true; }
void set_dim_enabled(bool on) { g_dim_enabled = on; }
bool dim_enabled() { return g_dim_enabled; }

void poll(bool on_battery) {
    const Backlight m = backlight_method();
    if (m == Backlight::None) return;
    if (!g_dimmed) g_user = get_raw(m);          // могли змінити клавішами Fn — беремо поточну
    const bool want_dim = g_dim_enabled && on_battery && idle_seconds() >= kDimAfterSeconds;
    if (want_dim && !g_dimmed && g_user > 5) {
        g_dimmed = true;
        set_raw(m, g_user * kDimPercentOfUser / 100);
    } else if (!want_dim && g_dimmed) {
        g_dimmed = false;
        set_raw(m, g_user);
    }
}

} // namespace power
