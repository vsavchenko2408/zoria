// USB: контролери UHCI (USB 1.1) і миша за "boot protocol" HID.
// Високошвидкісний EHCI ми не запускаємо, а віддаємо всі порти його "компаньйонам" UHCI —
// для миші й клавіатури швидкості USB 1.1 більш ніж досить.
#pragma once
#include <stdint.h>

namespace usb {

void start();          // знайти контролери і запустити фоновий потік "usb"
void print_status();   // команда usb

} // namespace usb
