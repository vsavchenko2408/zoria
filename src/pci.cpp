#include "pci.hpp"
#include "io.hpp"
#include "console.hpp"

namespace pci {

namespace {

constexpr uint16_t CONFIG_ADDRESS = 0xCF8;
constexpr uint16_t CONFIG_DATA    = 0xCFC;

const char* vendor_name(uint16_t id) {
    switch (id) {
        case 0x8086: return "Intel";
        case 0x10DE: return "NVIDIA";
        case 0x1002: return "AMD/ATI";
        case 0x10EC: return "Realtek";
        case 0x14E4: return "Broadcom";
        case 0x168C: return "Atheros";
        case 0x1180: return "Ricoh";
        case 0x104C: return "TI";
        case 0x1234: return "QEMU";
        case 0x1B36: return "RedHat";
        default:     return "?";
    }
}

// Клас/підклас — стандартні коди з PCI-специфікації.
const char* class_name(uint8_t cls, uint8_t sub, uint8_t prog_if) {
    switch (cls) {
        case 0x01:
            if (sub == 0x01) return "Disk: IDE";
            if (sub == 0x06) return prog_if == 0x01 ? "Disk: SATA AHCI" : "Disk: SATA";
            return "Storage";
        case 0x02: return sub == 0x80 ? "Network (Wi-Fi?)" : "Network: Ethernet";
        case 0x03: return "VIDEO";
        case 0x04: return sub == 0x03 ? "Audio (HDA)" : "Multimedia";
        case 0x06:
            if (sub == 0x00) return "Host bridge";
            if (sub == 0x01) return "ISA/LPC bridge";
            if (sub == 0x04) return "PCI bridge";
            return "Bridge";
        case 0x07: return "Communication";
        case 0x08: return "System periph.";
        case 0x0C:
            if (sub == 0x03) {
                switch (prog_if) {
                    case 0x00: return "USB 1.1 (UHCI)";
                    case 0x10: return "USB 1.1 (OHCI)";
                    case 0x20: return "USB 2.0 (EHCI)";
                    case 0x30: return "USB 3 (xHCI)";
                }
                return "USB";
            }
            if (sub == 0x05) return "SMBus";
            if (sub == 0x00) return "FireWire";
            return "Serial bus";
        case 0x0D: return "Wireless";
        default:   return "Other";
    }
}

void print_padded(const char* s, unsigned width) {
    unsigned n = 0;
    while (s[n]) console.print(s[n++]);
    while (n++ < width) console.print(' ');
}

} // namespace

namespace {
uint32_t config_address(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t offset) {
    return (1u << 31) | (uint32_t(bus) << 16) | (uint32_t(dev) << 11) | (uint32_t(fn) << 8) | (offset & 0xFC);
}
} // namespace

void write32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t offset, uint32_t value) {
    io::outl(CONFIG_ADDRESS, config_address(bus, dev, fn, offset));
    io::outl(CONFIG_DATA, value);
}

uint32_t read32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t offset) {
    const uint32_t address = (1u << 31)            // біт "увімкнено"
                           | (uint32_t(bus) << 16)
                           | (uint32_t(dev) << 11)
                           | (uint32_t(fn)  << 8)
                           | (offset & 0xFC);
    io::outl(CONFIG_ADDRESS, address);
    return io::inl(CONFIG_DATA);
}

unsigned print_all_devices() {
    unsigned count = 0;
    for (unsigned bus = 0; bus < 256; ++bus) {
        for (uint8_t dev = 0; dev < 32; ++dev) {
            for (uint8_t fn = 0; fn < 8; ++fn) {
                const uint32_t id = read32(bus, dev, fn, 0x00);
                const uint16_t vendor = id & 0xFFFF;
                if (vendor == 0xFFFF) {
                    if (fn == 0) break; // слот порожній
                    continue;
                }
                const uint16_t device = id >> 16;
                const uint32_t class_reg = read32(bus, dev, fn, 0x08);
                const uint8_t cls = class_reg >> 24, sub = class_reg >> 16, prog_if = class_reg >> 8;

                const bool important = cls == 0x03 || cls == 0x01 || cls == 0x02 || cls == 0x0D ||
                                       (cls == 0x0C && sub == 0x03);
                console.set_color(important ? Color{255, 210, 90} : Color{200, 200, 200});

                console.hex(bus, 2).print(':').hex(dev, 2).print('.').dec(fn).print("  ")
                       .hex(vendor, 4).print(':').hex(device, 4).print("  ");
                print_padded(vendor_name(vendor), 9);
                console.print(class_name(cls, sub, prog_if))
                       .print(" [").hex(cls, 2).print('/').hex(sub, 2).print('/').hex(prog_if, 2).print("]\n");
                ++count;

                // Якщо пристрій не багатофункційний — інші функції не перевіряємо.
                if (fn == 0 && !((read32(bus, dev, 0, 0x0C) >> 16) & 0x80)) break;
            }
        }
    }
    console.set_color({220, 220, 220});
    return count;
}

} // namespace pci
