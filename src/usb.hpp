// USB: контролери EHCI (USB 2.0: флешки, Wi-Fi) і UHCI (USB 1.1: миша за "boot protocol" HID).
// Повільні пристрої EHCI передає своїм "компаньйонам" UHCI.
#pragma once
#include <stdint.h>

namespace usb {

void start();          // знайти контролери і запустити фоновий потік "usb"
void resume();         // після сну: контролери наново, пристрої перелічити
void print_status();   // команда usb

} // namespace usb
