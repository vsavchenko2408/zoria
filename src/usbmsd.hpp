// USB-флешки (Mass Storage, Bulk-Only Transport + команди SCSI).
// Розділи з FAT32 монтуються як /usb0p1, /usb0p2 ... (або /usb0, якщо FAT на всю флешку).
#pragma once

namespace usb { struct Device; }

namespace usbmsd {

bool probe(usb::Device* d);     // наш пристрій? — підготувати і підмонтувати
void detach(usb::Device* d);    // флешку витягли — прибрати точки монтування

} // namespace usbmsd
