// Вибір адаптера Wi-Fi: USB RTL8188EU, якщо його підключено, інакше вбудований Intel 5100.
#include "wifi.hpp"
#include "wifi_hw.hpp"
#include "console.hpp"

namespace wifi {

namespace {
volatile int g_mode = 0;
bool usb() { return g_mode == 2 || (g_mode == 0 && rtl::attached()); }
}

bool use_usb() { return usb(); }
void set_adapter_mode(int m) {
    if (m < 0 || m > 2 || m == g_mode) return;
    const bool was = usb();
    g_mode = m;
    if (was != usb()) {                                   // перемкнулись — старий адаптер відпускає мережу
        wlan_adapter_gone();
        if (usb()) rtl::request_scan(); else iwl::request_scan();
    }
}
int adapter_mode() { return g_mode; }
const char* adapter_name() {
    if (usb()) return rtl::attached() ? "USB adapter (RTL8188EU)" : "USB adapter (not plugged in)";
    return iwl::present() ? "built-in (Intel 5100)" : "built-in";
}

bool hw_ready() { return usb() ? rtl::hw_ready() : iwl::hw_ready(); }
const uint8_t* hw_mac() { return usb() ? rtl::hw_mac() : iwl::hw_mac(); }
void hw_set_channel(int channel) { if (usb()) rtl::hw_set_channel(channel); else iwl::hw_set_channel(channel); }
void hw_join(const uint8_t bssid[6]) { if (usb()) rtl::hw_join(bssid); else iwl::hw_join(bssid); }
void hw_assoc(uint16_t aid) { if (!usb()) iwl::hw_assoc(aid); }
void hw_leave() { if (usb()) rtl::hw_leave(); else iwl::hw_leave(); }
bool hw_send(const uint8_t* frame, int len, bool mgmt) { return usb() ? rtl::hw_send(frame, len, mgmt) : iwl::hw_send(frame, len, mgmt); }
void hw_pause_scan(bool pause) { rtl::hw_pause_scan(pause); iwl::hw_pause_scan(pause); }

bool probe(usb::Device* d) { return rtl::probe(d); }
void detach(usb::Device* d) {
    const bool was = usb();
    rtl::detach(d);
    if (was && !usb()) iwl::request_scan();            // USB-адаптер витягли — працює вбудований
}

bool present() { return usb() ? rtl::present() : iwl::present(); }
const char* status() { return usb() ? rtl::status() : iwl::status(); }
bool scanning() { return usb() ? rtl::scanning() : iwl::scanning(); }
void request_scan() { if (usb()) rtl::request_scan(); else iwl::request_scan(); }
int networks(Network* out, int max) { return usb() ? rtl::networks(out, max) : iwl::networks(out, max); }

void start_builtin() { iwl::start(); }
void resume_builtin() { iwl::resume(); }

void print_log() {
    if (usb()) {
        rtl::print_log();
        console.print("Built-in Wi-Fi (Intel): ").print(iwl::status()).print(" - not used now\n");
    } else {
        iwl::print_log();
        if (rtl::attached()) console.print("USB Wi-Fi: plugged in, not used now (Settings > Network)\n");
    }
    print_connect_log();
    console.print("  connection: ").print(connect_status());
    if (connected()) console.print(" to ").print(connected_ssid());
    console.print('\n');
    static Network nets[32];
    const int n = networks(nets, 32);
    for (int i = 0; i < n; ++i) {
        console.print("  ").print(nets[i].ssid[0] ? nets[i].ssid : "(hidden)").print("  ch ").dec(uint64_t(nets[i].channel))
               .print("  ").print(nets[i].rssi < 0 ? "-" : "").dec(uint64_t(nets[i].rssi < 0 ? -nets[i].rssi : nets[i].rssi))
               .print(" dBm").print(nets[i].secured ? (nets[i].wpa2 ? "  WPA2" : "  locked") : "  open").print('\n');
    }
}

} // namespace wifi
