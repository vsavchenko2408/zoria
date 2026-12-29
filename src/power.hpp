// Енергозбереження: яскравість екрана і затемнення, коли ноутбук на батареї
// і ним не користуються. (Частотою процесора керує cpufreq.)
#pragma once
#include <stdint.h>

namespace power {

// Яскравість. Ноутбуки керують підсвіткою по-різному, тому пробуємо по черзі:
// ШІМ відеокарти (BLC_PWM_CTL), ACPI (_BCM екрана), старий байт LBPC.
enum class Backlight { None, Pwm, Acpi, Lbpc };
Backlight backlight_method();
const char* backlight_method_name();
unsigned brightness();                          // відсотки
bool set_brightness(unsigned percent);          // 5..100, запам'ятовується як вибір користувача

void note_input();          // з переривань клавіатури і миші: людина щось робить
uint64_t idle_seconds();    // скільки секунд без натискань і рухів миші
void poll(bool on_battery); // з потоку ACPI кілька разів на секунду
bool dimmed();
void set_dim_enabled(bool on);   // налаштування: затемнювати чи ні
bool dim_enabled();

constexpr unsigned kDimAfterSeconds = 60;
constexpr unsigned kDimPercentOfUser = 30;   // яскравість при затемненні — 30% від вибраної

} // namespace power
