// EHCI — контролер USB 2.0 (480 Мбіт/с). Високошвидкісні пристрої (флешки, Wi-Fi-адаптер)
// працюють через нього; повільні (миша, клавіатура) віддаються компаньйонам UHCI.
#pragma once
#include <stdint.h>

namespace ehci {

void init(uint8_t bus, uint8_t dev, uint8_t fn);   // забрати в BIOS, скинути, запустити
void poll();                                        // підключення/відключення (з потоку "usb")
void resume();                                      // після сну
void print_status();                                // команда usb
int count();

} // namespace ehci
