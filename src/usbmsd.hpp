// USB-флешки (Mass Storage, Bulk-Only Transport + команди SCSI).
// Розділи з FAT32 монтуються як /usb0p1, /usb0p2 ... (або /usb0, якщо FAT на всю флешку).
#pragma once

namespace usb { struct Device; }

namespace usbmsd {

bool probe(usb::Device* d);     // наш пристрій? — підготувати і підмонтувати
void detach(usb::Device* d);
bool eject(int slot);             // безпечно вийняти: записати все, зупинити флешку, відмонтувати    // флешку витягли — прибрати точки монтування

// Сповіщення для робочого столу: флешку вставили (mount — перша точка монтування або "",
// detail — розмір чи причина, чому не відкрилась) або витягли.
using Event = void (*)(int slot, bool added, const char* mount, const char* detail);
void set_event_handler(Event handler);

} // namespace usbmsd
