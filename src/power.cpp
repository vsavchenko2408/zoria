#include "power.hpp"
#include "timer.hpp"
#include "gm45.hpp"

namespace power {

namespace {
volatile uint64_t g_last_input = 0;
bool g_dimmed = false;
}

void note_input() { g_last_input = timer::ticks(); }

uint64_t idle_seconds() { return (timer::ticks() - g_last_input) / timer::kHz; }

bool dimmed() { return g_dimmed; }

void poll(bool on_battery) {
    if (!gm45::backlight_available()) return;
    if (!g_dimmed) gm45::remember_backlight();
    const bool want_dim = on_battery && idle_seconds() >= kDimAfterSeconds;
    if (want_dim && !g_dimmed) {
        g_dimmed = true;
        gm45::set_backlight_percent(gm45::backlight_user_percent() * kDimPercentOfUser / 100, false);
    } else if (!want_dim && g_dimmed) {
        g_dimmed = false;
        gm45::set_backlight_percent(gm45::backlight_user_percent(), false);
    }
}

} // namespace power
