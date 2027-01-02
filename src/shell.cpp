#include "wifi.hpp"
#include "shell.hpp"
#include "console.hpp"
#include "keyboard.hpp"
#include "pci.hpp"
#include "rtc.hpp"
#include "sysinfo.hpp"
#include "timer.hpp"
#include "io.hpp"
#include "lock.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "heap.hpp"
#include "gm45.hpp"
#include "screen.hpp"
#include "apps.hpp"
#include "gui.hpp"
#include "mouse.hpp"
#include "scheduler.hpp"
#include "vfs.hpp"
#include "storage.hpp"
#include "process.hpp"
#include "acpi.hpp"
#include "installer.hpp"
#include "net.hpp"
#include "hda.hpp"
#include "sdhci.hpp"
#include "usb.hpp"
#include "cpufreq.hpp"
#include "smp.hpp"
#include "crypto.hpp"
#include "power.hpp"
#include "version.hpp"
#include "oshell.hpp"

namespace shell {

namespace {

constexpr unsigned kMaxLine = 120;
constexpr int kHistory = 32;
constexpr int kMaxBackground = 8;
constexpr int kMaxMatches = 64;
struct Match { char name[vfs::kMaxName]; bool is_dir; };

// Стан однієї оболонки. Терміналів (і оболонок) може бути кілька — у кожної свій стан,
// а потік оболонки знаходить його через sched::current()->shell.
struct State {
    char line[kMaxLine + 1];
    unsigned len = 0;
    // Історія команд: стрілка вгору — старіші, вниз — новіші.
    char history[kHistory][kMaxLine + 1];
    int hist_count = 0;   // скільки збережено (до kHistory)
    int hist_pos = 0;     // 0 = нова команда, 1 = остання, 2 = передостання...
    char draft[kMaxLine + 1]; // що було набрано до гортання історії
    char cwd[vfs::kMaxPath] = "/initrd"; // поточна тека
    int confirm_disk = -1;      // чекаємо "YES" для format/install цього диска
    bool confirm_install = false;
    proc::Process* background[kMaxBackground] = {};   // програми, запущені у фоні
    proc::Process* foreground = nullptr;              // програма, якої зараз чекаємо
    Match matches[kMaxMatches];
    int match_count = 0;
    const char* match_prefix = "";
    Console* con = nullptr;
    void* window = nullptr;       // вікно терміналу
    sched::Thread* thread = nullptr;
    bool greeted = false;
};

// Програми без терміналу (запущені з меню або з закритого терміналу): прибираємо, коли завершаться.
constexpr int kMaxOrphans = 16;
proc::Process* g_orphans[kMaxOrphans] = {};

void adopt_orphan(proc::Process* p) {
    IrqGuard guard;
    for (auto*& slot : g_orphans) if (!slot) { slot = p; return; }
}

State* cur() { return static_cast<State*>(sched::current()->shell); }

// Старі імена змінних — тепер поля стану поточної оболонки.
#define g_line            (cur()->line)
#define g_len             (cur()->len)
#define g_history         (cur()->history)
#define g_hist_count      (cur()->hist_count)
#define g_hist_pos        (cur()->hist_pos)
#define g_draft           (cur()->draft)
#define g_cwd             (cur()->cwd)
#define g_confirm_disk    (cur()->confirm_disk)
#define g_confirm_install (cur()->confirm_install)
#define g_background      (cur()->background)
#define g_matches         (cur()->matches)
#define g_match_count     (cur()->match_count)
#define g_match_prefix    (cur()->match_prefix)

const Color kPromptColor{255, 170, 60};
const Color kText{220, 220, 220};
const Color kAccent{120, 220, 255};

bool equals(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

// Чи починається рядок з команди cmd (і далі пробіл або кінець)? Повертає аргументи.
const char* match(const char* line, const char* cmd) {
    while (*cmd && *line == *cmd) { ++line; ++cmd; }
    if (*cmd) return nullptr;
    if (*line == '\0') return line;
    if (*line == ' ') return line + 1;
    return nullptr;
}

void prompt() {
    console.set_color(kPromptColor);
    console.print("zoria:").print(g_cwd).print("> ");
    console.set_color(kText);
    console.show_cursor(true);
}

void cmd_help() {   // терміналу 57 колонок — кожен рядок коротший
    console.set_color(kAccent);
    console.print("Commands:\n");
    console.set_color(kText);
    console.print("  files   ls cd cat pwd mkdir touch rm cp df echo sum\n")
           .print("  system  info fetch mem ps perms kill pci disks usb uptime\n")
           .print("  power   battery  cpu [auto|fast|slow]  brightness N\n")
           .print("  screen  clear  sysmon\n")
           .print("  sound   sound  volume N  beep [HZ [MS]]  play FILE.wav  rec FILE.wav\n")
           .print("  power   suspend (sleep)  lid on|off  battery  reboot  poweroff\n")
           .print("  network net  wifi [scan]  ping HOST  dns NAME\n")
           .print("          http HOST [PATH]\n")
           .print("  disk    format hd0 (ERASES it)  install hd0\n")
           .print("  update  install the version from a USB stick\n")
           .print("Tables: ls|ps|nets|mounts | where size > 1MB | sort -size\n")
           .print("  | first 5 | last 5 | select name,size | count | save f.csv\n")
           .print("  off     reboot  poweroff\n")
           .print("echo TEXT > FILE writes a file, >> appends.\n")
           .print("Programs: files, web, get URL, edit, zcc, play, paint, calc, notes, sysinfo.\n")
           .print("Up/Down: history.  Tab: completes names.\n");
}

void print_datetime(const rtc::DateTime& t) {
    console.dec(t.year).print('-').dec(t.month, 2).print('-').dec(t.day, 2).print("  ")
           .dec(t.hour, 2).print(':').dec(t.minute, 2).print(':').dec(t.second, 2);
}

void cmd_time() {
    console.print("Local: ");
    print_datetime(rtc::local_now());
    console.print("  (Denmark, CET/CEST)\nUTC:   ");
    print_datetime(rtc::now());
    console.print("  (hardware clock)\n");
}

// ---- fetch: логотип і коротко про систему (як neofetch/fastfetch) ---------------------
uint64_t slen(const char* s) { uint64_t n = 0; while (s[n]) ++n; return n; }
void count_entry(const vfs::Entry& e, void* ctx) { if (!e.is_dir) ++*static_cast<int*>(ctx); }

void cmd_fetch() {
    static const char* logo[] = {
        "      .      ",
        "     ,O,     ",
        "'ooooOOOoooo'",
        "  `OOOOOOO`  ",
        "   OOO'OOO   ",
        "  OO'   'OO  ",
        " O'       'O ",
    };
    constexpr int kLogo = 7;
    const Color c_logo{255, 170, 60}, c_label{255, 140, 60}, c_text{225, 225, 235}, c_dim{140, 140, 170};

    // Рядки праворуч: "мітка" і значення.
    char lines[14][2][64] = {};
    int n = 0;
    auto add = [&](const char* label, const char* a, const char* b = "", const char* c = "") {
        if (n >= 14) return;
        int k = 0;
        for (; label[k] && k < 63; ++k) lines[n][0][k] = label[k];
        k = 0;
        const char* parts[3] = {a, b, c};
        for (const char* part : parts) for (; *part && k < 63; ++part) lines[n][1][k++] = *part;
        ++n;
    };
    auto num = [](uint64_t v, char* out) { char t[21]; int k = 0; do { t[k++] = char('0' + v % 10); v /= 10; } while (v); int i = 0; while (k) out[i++] = t[--k]; out[i] = 0; };

    add("", "you@zoria");
    add("", "---------");
    add("OS", "Zoria OS v" ZORIA_VERSION " x86_64");
    add("Kernel", "Zoria (own, not Linux/Unix)");
    {
        const uint64_t sec = timer::ticks() / timer::kHz;
        char h[24], m[24], buf[64];
        num(sec / 3600, h); num(sec / 60 % 60, m);
        int k = 0;
        for (const char* p = h; *p; ++p) buf[k++] = *p;
        buf[k++] = 'h'; buf[k++] = ' ';
        for (const char* p = m; *p; ++p) buf[k++] = *p;
        buf[k++] = 'm'; buf[k] = 0;
        add("Uptime", buf);
    }
    {
        int programs = 0;
        vfs::list("/initrd/bin", count_entry, &programs);
        char p[24]; num(uint64_t(programs), p);
        add("Programs", p, " (/initrd/bin)");
    }
    add("Shell", "Zoria shell");
    {
        uint64_t w, h; sysinfo::screen_size(w, h);
        char a[24], b[24], sc[24], buf[64];
        num(w, a); num(h, b); num(uint64_t(gui::desktop.scale()), sc);
        int k = 0;
        for (const char* p = a; *p; ++p) buf[k++] = *p;
        buf[k++] = 'x';
        for (const char* p = b; *p; ++p) buf[k++] = *p;
        const char* t = " at ";
        for (; *t; ++t) buf[k++] = *t;
        for (const char* p = sc; *p; ++p) buf[k++] = *p;
        buf[k++] = '%'; buf[k] = 0;
        add("Display", buf);
    }
    add("Desktop", "Zoria desktop");
    {
        char cpu[49]; sysinfo::cpu_name(cpu);
        add("CPU", cpu);
        char c[24]; num(uint64_t(smp::count()), c); add("Cores", c);
        const uint32_t mhz = cpufreq::current_mhz();
        if (mhz) { char m[24]; num(mhz, m); add("CPU speed", m, " MHz"); }
    }
    {
        const uint64_t total = pmm::total_pages() * pmm::kPageSize / (1024 * 1024);
        const uint64_t used = pmm::used_pages() * pmm::kPageSize / (1024 * 1024);
        char a[24], b[24]; num(used, a); num(total, b);
        char buf[64]; int k = 0;
        for (const char* p = a; *p; ++p) buf[k++] = *p;
        const char* mid = " MB / ";
        for (; *mid; ++mid) buf[k++] = *mid;
        for (const char* p = b; *p; ++p) buf[k++] = *p;
        buf[k] = 0;
        add("Memory", buf, " MB");
    }
    {
        acpi::Battery bat;
        if (acpi::battery(bat) && bat.present) {
            char p[24]; num(bat.percent, p);
            add("Battery", p, "%", bat.charging ? " (charging)" : bat.discharging ? " (on battery)" : "");
        }
    }
    {
        const net::Config c = net::config();
        if (c.configured) {
            char ip[16]; net::format_ip(c.ip, ip);
            if (wifi::connected()) add("Network", wifi::connected_ssid(), "  ", ip);
            else add("Network", c.driver, "  ", ip);
        } else {
            add("Network", wifi::present() ? "Wi-Fi, not connected" : "not connected");
        }
    }

    // Довгі значення обрізаємо по ширині терміналу, щоб не ламати картинку.
    const int width = int(console.columns());
    for (int i = 0; i < n; ++i) {
        int room = width - 15 - (lines[i][0][0] ? int(slen(lines[i][0])) + 2 : 0);
        if (room < 4) room = 4;
        if (int(slen(lines[i][1])) > room && room < 63) {
            lines[i][1][room - 2] = '.'; lines[i][1][room - 1] = '.'; lines[i][1][room] = 0;
        }
    }
    const int rows = n > kLogo ? n : kLogo;
    for (int i = 0; i < rows; ++i) {
        console.set_color(c_logo);
        console.print(i < kLogo ? logo[i] : "             ").print("  ");
        if (i < n) {
            if (lines[i][0][0]) {
                console.set_color(c_label);
                console.print(lines[i][0]).print(": ");
                console.set_color(c_text);
                console.print(lines[i][1]);
            } else {
                console.set_color(i == 0 ? c_label : c_dim);
                console.print(lines[i][1]);
            }
        }
        console.print('\n');
    }
    // Палітра, як у fastfetch.
    console.print("               ");
    const Color pal[8] = {{40, 40, 52}, {230, 70, 60}, {90, 220, 120}, {255, 210, 80},
                          {80, 140, 255}, {200, 110, 240}, {90, 210, 230}, {230, 230, 240}};
    for (const Color& c : pal) { console.set_color(c); console.print("###"); }
    console.set_color(c_text);
    console.print('\n');
}

void cmd_uptime() {
    const uint64_t s = timer::ticks() / timer::kHz;
    console.dec(s / 3600).print("h ").dec(s / 60 % 60).print("m ").dec(s % 60).print("s  (")
           .dec(timer::ticks()).print(" ticks)\n");
}

[[noreturn]] void cmd_reboot() {
    console.print("Rebooting...\n");
    timer::sleep_ms(300);
    acpi::reboot();                       // спершу правильний спосіб через ACPI
    // Попросити контролер клавіатури "смикнути" лінію RESET процесора.
    for (int i = 0; i < 1000 && (io::inb(0x64) & 0x02); ++i) {}
    io::outb(0x64, 0xFE);
    // Запасний варіант: регістр скидання чипсета (порт 0xCF9).
    io::outb(0xCF9, 0x06);
    io::halt_forever();
}

void print_size(uint64_t bytes) {
    if (bytes >= 10ull * 1024 * 1024) console.dec(bytes / (1024 * 1024)).print(" MB");
    else if (bytes >= 10 * 1024)      console.dec(bytes / 1024).print(" KB");
    else                              console.dec(bytes).print(" B");
}

void cmd_mem() {
    const uint64_t total = pmm::total_pages(), used = pmm::used_pages();
    console.print("Physical: ");
    print_size(total * pmm::kPageSize);
    console.print(" total, ");
    print_size(used * pmm::kPageSize);
    console.print(" used, ");
    print_size((total - used) * pmm::kPageSize);
    console.print(" free  (4 KB pages: ").dec(used).print('/').dec(total).print(")\n");

    const auto h = heap::stats();
    console.print("Heap:     ");
    print_size(h.mapped_bytes);
    console.print(" mapped, ");
    print_size(h.used_bytes);
    console.print(" used, ");
    print_size(h.free_bytes);
    console.print(" free, ").dec(h.blocks).print(" blocks (").dec(h.free_blocks).print(" free)\n");
}

const char* state_name(sched::State st) {
    switch (st) {
        case sched::State::Ready:    return "ready   ";
        case sched::State::Running:  return "RUNNING ";
        case sched::State::Sleeping: return "sleeping";
        case sched::State::Dead:     return "dead    ";
    }
    return "?";
}

// perms — права запущених програм і збережені "Always allow"; perms forget NAME|all
void cmd_perms(const char* arg) {
    while (*arg == ' ') ++arg;
    if (arg[0] == 'f' && arg[1] == 'o' && arg[2] == 'r' && arg[3] == 'g' && arg[4] == 'e' && arg[5] == 't') {
        const char* name = arg + 6;
        while (*name == ' ') ++name;
        if (!*name) { console.print("usage: perms forget NAME   (or: perms forget all)\n"); return; }
        const int n = perms::forget(name);
        console.print("Removed ").dec(uint64_t(n)).print(n == 1 ? " saved permission.\n" : " saved permissions.\n");
        return;
    }
    console.set_color(kAccent);
    console.print("Running programs and what they may do:\n");
    console.set_color(kText);
    struct Row { char name[24]; char what[200]; };
    static Row rows[32];
    int n = 0;
    {
        IrqGuard g;
        for (int i = 0; i < sched::count() && n < 32; ++i) {
            const sched::Thread* t = sched::at(i);
            if (!t->process) continue;
            const auto* pr = static_cast<const proc::Process*>(t->process);
            for (int k = 0; k < 24; ++k) rows[n].name[k] = pr->name[k];
            perms::describe(pr->perms, rows[n].what, sizeof rows[n].what);
            ++n;
        }
    }
    if (!n) console.print("  (no programs running)\n");
    for (int i = 0; i < n; ++i) console.print("  ").print(rows[i].name).print(": ").print(rows[i].what).print("\n");
    console.set_color(kAccent);
    console.print("Saved with \"Always allow\":\n");
    console.set_color(kText);
    perms::list_saved([](const char* t) { console.print(t).print("\n"); });
    console.print("Built-in programs: /initrd/etc/permissions.  perms forget NAME — take back.\n");
}

void run_install(int index, const char* version = ZORIA_VERSION);
// ---- update: поставити нову версію з флешки, не перезавантажуючись -----------------
// На флешці (FAT32) мають бути файли kernel і initrd.tar — ті самі, що й для пункту меню
// "update from USB stick". Ваші файли й налаштування на диску лишаються.
uint8_t* read_whole(const char* path, uint64_t& size, uint64_t max) {
    vfs::Entry e;
    if (!vfs::stat(path, e) || e.is_dir || e.size == 0 || e.size > max) return nullptr;
    auto* buf = new uint8_t[e.size];
    if (vfs::read(path, 0, buf, e.size) != int64_t(e.size)) { delete[] buf; return nullptr; }
    size = e.size;
    return buf;
}

// Флешка (/usbN...), на якій є файл name. root — "/usb0p1".
bool find_on_stick(const char* name, char root[32]) {
    for (int i = 0; i < vfs::mount_count(); ++i) {
        const char* m = vfs::mount_name(i);
        if (!(m[0] == 'u' && m[1] == 's' && m[2] == 'b')) continue;
        char path[vfs::kMaxPath];
        int n = 0;
        path[n++] = '/';
        for (int k = 0; m[k] && n < 30; ++k) path[n++] = m[k];
        path[n] = 0;
        for (int k = 0; k <= n; ++k) root[k] = path[k];
        path[n++] = '/';
        for (int k = 0; name[k] && n < vfs::kMaxPath - 1; ++k) path[n++] = name[k];
        path[n] = 0;
        vfs::Entry e;
        if (vfs::stat(path, e) && !e.is_dir) return true;
    }
    return false;
}

void join(char* out, const char* a, const char* b) {
    int n = 0;
    for (; a[n] && n < vfs::kMaxPath - 2; ++n) out[n] = a[n];
    out[n++] = '/';
    for (int k = 0; b[k] && n < vfs::kMaxPath - 1; ++k) out[n++] = b[k];
    out[n] = 0;
}

void cmd_update(const char* arg) {
    while (*arg == ' ') ++arg;
    if (arg[0]) { console.print("usage: update   (USB stick with kernel and initrd.tar)\n"); return; }
    if (storage::disk_count() == 0) { console.print("No SATA disk found.\n"); return; }
    char root[32], path[vfs::kMaxPath];
    if (!find_on_stick("kernel", root)) { console.print("No update on a USB stick (need kernel and initrd.tar).\n"); return; }
    console.print("Reading the update from ").print(root).print("...\n");
    console.flush();
    uint64_t ks = 0, is = 0;
    join(path, root, "kernel");
    uint8_t* kernel = read_whole(path, ks, 32ull * 1024 * 1024);
    join(path, root, "initrd.tar");
    uint8_t* initrd = read_whole(path, is, 128ull * 1024 * 1024);
    if (!kernel || !initrd) { console.print("Cannot read kernel / initrd.tar from ").print(root).print("\n"); delete[] kernel; delete[] initrd; return; }
    // Версія — з рядка привітання всередині нового ядра.
    char ver[16] = "?";
    const char* pat = "Zoria OS v";
    for (uint64_t i = 0; i + 20 < ks; ++i) {
        int k = 0;
        while (pat[k] && kernel[i + k] == uint8_t(pat[k])) ++k;
        if (pat[k]) continue;
        int n = 0;
        for (uint64_t j = i + 10; j < ks && n < 15 && ((kernel[j] >= '0' && kernel[j] <= '9') || kernel[j] == '.'); ++j) ver[n++] = char(kernel[j]);
        while (n && ver[n - 1] == '.') --n;
        ver[n] = 0;
        if (n) break;
    }
    console.print("Found Zoria v").print(ver).print(", installing...\n");
    installer::set_boot_files(kernel, ks, initrd, is, nullptr);   // файли лишаються в пам'яті до перезапуску
    run_install(0, ver);
}

void cmd_ps() {
    console.set_color(kAccent);
    console.print(" ID  NAME          STATE     CPU   TIME\n");
    console.set_color(kText);
    // Копіюємо дані під захистом, а друкуємо вже без нього.
    struct Row { uint32_t id; char name[24]; sched::State st; uint64_t pct, used; bool crit; };
    Row rows[64];
    int n = 0;
    {
        IrqGuard g;
        for (int i = 0; i < sched::count() && n < 64; ++i) {
            const sched::Thread* t = sched::at(i);
            rows[n] = {t->id, {}, t->state, t->ticks_last_window * 100 / timer::kHz, t->ticks_used, t->critical};
            for (int k = 0; k < 24; ++k) rows[n].name[k] = t->name[k];
            ++n;
        }
    }
    for (int i = 0; i < n; ++i) {
        const Row& r = rows[i];
        if (r.id < 10) console.print(' ');
        console.print(' ').dec(r.id).print("  ").print(r.name);
        for (int k = 0; r.name[k] || k < 14; ++k) if (!r.name[k]) console.print(' ');
        console.print(state_name(r.st)).print("  ");
        if (r.pct < 10) console.print(' ');
        if (r.pct < 100) console.print(' ');
        console.dec(r.pct).print("%  ").dec(r.used / timer::kHz).print('.').dec(r.used % timer::kHz, 2).print("s");
        if (r.crit) console.print(" *");
        console.print('\n');
    }
    console.print("* = system thread (cannot be killed)\n");
}

uint64_t parse_number(const char* s, bool& ok) {
    uint64_t v = 0;
    ok = *s != '\0';
    for (; *s; ++s) {
        if (*s < '0' || *s > '9') { ok = false; return 0; }
        v = v * 10 + uint64_t(*s - '0');
    }
    return v;
}

void cmd_kill(const char* args) {
    bool ok;
    const uint64_t id = parse_number(args, ok);
    if (!ok) { console.print("Usage: kill N   (see 'ps')\n"); return; }
    if (sched::kill(static_cast<uint32_t>(id))) console.print("Thread ").dec(id).print(" stopped.\n");
    else console.print("Cannot stop thread ").dec(id).print(" (not found or system thread).\n");
}

void print_entry(const vfs::Entry& e, void*) {
    if (e.is_dir) {
        console.set_color(kAccent);
        console.print("  ").print(e.name).print("/\n");
        console.set_color(kText);
        return;
    }
    console.print("  ").print(e.name);
    int len = 0;
    while (e.name[len]) ++len;
    for (int i = len; i < 32; ++i) console.print(' ');
    console.dec(e.size).print(" B\n");
}

void cmd_ls(const char* arg) {
    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, arg, path);
    if (!vfs::list(path, print_entry, nullptr)) console.print("ls: cannot open ").print(path).print('\n');
}

void cmd_cd(const char* arg) {
    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, *arg ? arg : "/", path);
    vfs::Entry e;
    if (!vfs::stat(path, e) || !e.is_dir) { console.print("cd: no such folder: ").print(path).print('\n'); return; }
    for (int i = 0; i < vfs::kMaxPath; ++i) g_cwd[i] = path[i];
}

// sum ФАЙЛ — SHA-256 і швидкість читання (перевірити, що копія збігається з оригіналом).
void cmd_sum(const char* arg) {
    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, arg, path);
    vfs::Entry e;
    if (!*arg || !vfs::stat(path, e) || e.is_dir) { console.print("Usage: sum FILE   (SHA-256 of the file)\n"); return; }
    static uint8_t buf[64 * 1024];
    crypto::Sha256 h;
    uint64_t offset = 0;
    const uint64_t t0 = timer::ticks();
    for (;;) {
        const int64_t n = vfs::read(path, offset, buf, sizeof(buf));
        if (n < 0) { console.print("sum: read error at byte ").dec(offset).print('\n'); return; }
        if (n == 0) break;
        h.update(buf, size_t(n));
        offset += uint64_t(n);
    }
    uint8_t d[32];
    h.final(d);
    for (int i = 0; i < 32; ++i) console.hex(d[i], 2);
    const uint64_t ms = (timer::ticks() - t0) * 1000 / timer::kHz;
    console.print("  ").dec(offset).print(" bytes");
    if (ms) console.print(", ").dec(offset / ms).print(" KB/s");
    console.print('\n');
}

void cmd_cat(const char* arg) {
    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, arg, path);
    vfs::Entry e;
    if (!*arg || !vfs::stat(path, e) || e.is_dir) { console.print("cat: no such file: ").print(path).print('\n'); return; }
    static char buf[4096];
    uint64_t offset = 0;
    bool last_newline = true;
    for (;;) {
        const int64_t n = vfs::read(path, offset, buf, sizeof(buf));
        if (n <= 0) break;
        for (int64_t i = 0; i < n; ++i) {
            const char c = buf[i];
            if (c == '\n' || (c >= ' ' && c <= '~') || (c & 0x80)) console.print(c);   // 0x80+ — UTF-8
            else if (c == '\t') console.print("    ");
            else if (c != '\r') console.print('.');
            last_newline = c == '\n';
        }
        offset += uint64_t(n);
        if (offset >= 256 * 1024) { console.print("\n[... file truncated at 256 KB ...]"); break; }
    }
    if (!last_newline) console.print('\n');
}

// ---- Запис файлів ---------------------------------------------------------------
bool check_writable(const char* path, const char* cmd) {
    if (vfs::writable(path)) return true;
    console.print(cmd).print(": read-only file system: ").print(path).print('\n');
    return false;
}

void cmd_mkdir(const char* arg) {
    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, arg, path);
    if (!*arg || !check_writable(path, "mkdir")) return;
    if (!vfs::mkdir(path)) console.print("mkdir: cannot create ").print(path).print('\n');
}

void cmd_touch(const char* arg) {
    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, arg, path);
    if (!*arg || !check_writable(path, "touch")) return;
    if (!vfs::create(path)) console.print("touch: cannot create ").print(path).print('\n');
}

void cmd_rm(const char* arg) {
    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, arg, path);
    if (!*arg || !check_writable(path, "rm")) return;
    if (!vfs::remove(path)) console.print("rm: cannot remove ").print(path).print(" (not found, or folder not empty)\n");
}

// echo TEXT > FILE  /  echo TEXT >> FILE  /  echo TEXT
void cmd_echo(const char* args) {
    const char* redirect = nullptr;
    bool append = false;
    for (const char* p = args; *p; ++p) if (*p == '>') { redirect = p; append = p[1] == '>'; break; }
    if (!redirect) { console.print(args).print('\n'); return; }

    char text[kMaxLine + 2];
    int n = int(redirect - args);
    while (n > 0 && args[n - 1] == ' ') --n;
    for (int i = 0; i < n; ++i) text[i] = args[i];
    text[n++] = '\n';
    const char* target = redirect + (append ? 2 : 1);
    while (*target == ' ') ++target;

    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, target, path);
    if (!*target || !check_writable(path, "echo")) return;
    if (!vfs::create(path)) { console.print("echo: cannot create ").print(path).print('\n'); return; }
    uint64_t offset = 0;
    vfs::Entry e;
    if (append && vfs::stat(path, e)) offset = e.size;
    else vfs::truncate(path);
    if (vfs::write(path, offset, text, uint64_t(n)) != n) console.print("echo: write failed\n");
}

void cmd_cp(const char* args) {
    // Два аргументи: джерело і призначення (без пробілів у іменах).
    char src_arg[vfs::kMaxPath], dst_arg[vfs::kMaxPath];
    int i = 0, k = 0;
    while (args[i] && args[i] != ' ' && k < vfs::kMaxPath - 1) src_arg[k++] = args[i++];
    src_arg[k] = '\0';
    while (args[i] == ' ') ++i;
    k = 0;
    while (args[i] && args[i] != ' ' && k < vfs::kMaxPath - 1) dst_arg[k++] = args[i++];
    dst_arg[k] = '\0';
    if (!src_arg[0] || !dst_arg[0]) { console.print("Usage: cp SOURCE DEST\n"); return; }

    char src[vfs::kMaxPath], dst[vfs::kMaxPath];
    vfs::resolve(g_cwd, src_arg, src);
    vfs::resolve(g_cwd, dst_arg, dst);
    vfs::Entry se, de;
    if (!vfs::stat(src, se) || se.is_dir) { console.print("cp: no such file: ").print(src).print('\n'); return; }
    if (vfs::stat(dst, de) && de.is_dir) {                // копія в теку — з тим самим ім'ям
        int n = 0;
        while (dst[n]) ++n;
        if (n > 1) dst[n++] = '/';
        for (int j = 0; se.name[j] && n < vfs::kMaxPath - 1; ++j) dst[n++] = se.name[j];
        dst[n] = '\0';
    }
    if (!check_writable(dst, "cp")) return;
    if (!vfs::create(dst) || !vfs::truncate(dst)) { console.print("cp: cannot create ").print(dst).print('\n'); return; }

    static uint8_t buf[64 * 1024];
    uint64_t offset = 0;
    const uint64_t start = timer::ticks();
    for (;;) {
        const int64_t n = vfs::read(src, offset, buf, sizeof(buf));
        if (n < 0) { console.print("cp: read error\n"); return; }
        if (n == 0) break;
        if (vfs::write(dst, offset, buf, uint64_t(n)) != n) { console.print("cp: write error (disk full?)\n"); return; }
        offset += uint64_t(n);
    }
    console.print("Copied ").dec(offset).print(" bytes to ").print(dst).print(" in ")
           .dec((timer::ticks() - start) * 1000 / timer::kHz).print(" ms\n");
}

void cmd_df() {
    console.set_color(kAccent);
    console.print(" MOUNT     TYPE              SIZE       FREE\n");
    console.set_color(kText);
    for (int i = 0; i < vfs::mount_count(); ++i) {
        vfs::FileSystem* fs = vfs::mount_fs(i);
        const char* name = vfs::mount_name(i);
        console.print(" /").print(name);
        int n = 1; while (name[n - 1]) ++n;
        for (; n < 10; ++n) console.print(' ');
        const char* t = fs->type();
        console.print(t);
        int tl = 0; while (t[tl]) ++tl;
        for (; tl < 18; ++tl) console.print(' ');
        uint64_t total, free;
        if (fs->space(total, free)) {
            console.dec(total / (1024 * 1024)).print(" MB   ").dec(free / (1024 * 1024)).print(" MB");
        } else {
            console.print("-          -");
        }
        console.print(fs->writable() ? "\n" : "   (read-only)\n");
    }
}

// ---- Форматування диска ------------------------------------------------------------
void cmd_format(const char* arg) {
    if (arg[0] != 'h' || arg[1] != 'd' || arg[2] < '0' || arg[2] > '9' || arg[3]) {
        console.print("Usage: format hd0   (see 'disks')\n");
        return;
    }
    const int index = arg[2] - '0';
    if (index >= storage::disk_count()) { console.print("No such disk: ").print(arg).print('\n'); return; }
    console.set_color({255, 90, 90});
    console.print("WARNING: this ERASES EVERYTHING on hd").dec(index).print(": ")
           .print(storage::disk_model(index)).print(", ").dec(storage::disk_sectors(index) / 2048 / 1024).print(" GB\n");
    console.set_color(kText);
    console.print("New layout: GPT, 512 MB 'ZORIA BOOT' (for a future bootloader),\n")
           .print("the rest is ext2 'Zoria'. Type YES (capitals) to continue: ");
    g_confirm_disk = index;
}

void format_progress(unsigned pct) {
    static unsigned last = 999;
    if (pct == last) return;
    if (pct / 10 != last / 10 || pct == 100) console.dec(pct).print("% ");
    last = pct;
}

void finish_format(const char* answer) {
    const int index = g_confirm_disk;
    g_confirm_disk = -1;
    if (!equals(answer, "YES")) { console.print("Cancelled, nothing was changed.\n"); return; }
    console.print("Formatting hd").dec(index).print("... ");
    const uint64_t start = timer::ticks();
    const bool ok = storage::format_disk(index, format_progress);
    console.print('\n');
    if (!ok) { console.set_color({255, 90, 90}); console.print("Format FAILED.\n"); console.set_color(kText); return; }
    console.set_color({90, 220, 120});
    console.print("Done in ").dec((timer::ticks() - start) / timer::kHz).print(" s. Your disk is now /hd")
           .dec(index).print("p2 (ext2, read/write).\n");
    console.set_color(kText);
    // Якщо поточна тека була на старому розділі — повертаємося в initrd.
    vfs::Entry e;
    if (!vfs::stat(g_cwd, e)) { const char* home = "/initrd"; for (int i = 0; i < 8; ++i) g_cwd[i] = home[i]; }
}

// ---- Встановлення на диск ------------------------------------------------------------
void install_log(const char* text) { console.print(text); }

int parse_disk(const char* arg, const char* usage) {
    if (arg[0] != 'h' || arg[1] != 'd' || arg[2] < '0' || arg[2] > '9' || arg[3]) {
        console.print(usage);
        return -1;
    }
    const int index = arg[2] - '0';
    if (index >= storage::disk_count()) { console.print("No such disk: ").print(arg).print('\n'); return -1; }
    return index;
}

void cmd_install(const char* arg) {
    const int index = parse_disk(arg, "Usage: install hd0   (see 'disks')\n");
    if (index < 0) return;
    console.print("Install Zoria v" ZORIA_VERSION " to hd").dec(index).print(": ").print(storage::disk_model(index)).print('\n')
           .print("Only the 512 MB 'ZORIA BOOT' partition and the boot code are rewritten.\n")
           .print("Your files on hd").dec(index).print("p2 stay. Type YES (capitals) to continue: ");
    g_confirm_disk = index;
    g_confirm_install = true;
}

void run_install(int index, const char* version) {
    const uint64_t start = timer::ticks();
    const bool ok = installer::install(index, install_log);
    if (!ok) return;
    console.set_color({90, 220, 120});
    console.print("Zoria v").print(version).print(" is on hd").dec(index).print(" (").dec((timer::ticks() - start) / timer::kHz)
           .print(" s). Remove the USB stick and type 'reboot'.\n");
    console.set_color(kText);
    vfs::Entry e;
    if (!vfs::stat(g_cwd, e)) { const char* home = "/initrd"; for (int i = 0; i < 8; ++i) g_cwd[i] = home[i]; }
}

// Пункт меню "update from USB stick": окремий потік, не залежить від того, чи відкрито термінал.
void boot_update_impl() {
    for (int i = 0; i < 100 && storage::disk_count() == 0; ++i) sched::sleep_ms(100);   // диск міг ще не знайтись
    sched::sleep_ms(1500);                                 // хай робочий стіл з'явиться — буде видно сповіщення
    if (Console* c = apps::first_terminal_console()) sched::current()->con = c;   // хід роботи — у термінал
    console.set_color(kAccent);
    console.print("\nUpdate mode: installing Zoria v" ZORIA_VERSION " from the USB stick to hd0...\n");
    console.set_color(kText);
    if (storage::disk_count() == 0) {
        console.print("No SATA disk found.\n");
        gui::desktop.notify("Update FAILED", "No disk found. The old version is unchanged.");
        return;
    }
    const bool ok = installer::install(0, install_log);
    console.set_color(ok ? Color{90, 220, 120} : Color{255, 110, 100});
    console.print(ok ? "Zoria v" ZORIA_VERSION " is installed. Remove the USB stick and restart.\n"
                     : "Update FAILED - the old version is still installed. Try the 'update' command.\n");
    console.set_color(kText);
    gui::desktop.notify(ok ? "Update installed" : "Update FAILED",
                 ok ? "Zoria v" ZORIA_VERSION " is on the disk. Remove the stick, restart."
                    : "Old version unchanged. Try 'update' in Terminal.");
}

void finish_install(const char* answer) {
    const int index = g_confirm_disk;
    g_confirm_disk = -1;
    g_confirm_install = false;
    if (!equals(answer, "YES")) { console.print("Cancelled, nothing was changed.\n"); return; }
    run_install(index);
}

// ---- Запуск програм ------------------------------------------------------------
// Шукаємо: шлях як є (якщо є '/'), потім поточна тека, потім /initrd/bin.
bool find_program(const char* name, char out[vfs::kMaxPath]) {
    vfs::Entry e;
    bool has_slash = false;
    for (const char* p = name; *p; ++p) if (*p == '/') has_slash = true;
    vfs::resolve(cur() ? g_cwd : "/initrd", name, out);   // з меню (без оболонки) — від /initrd
    if (vfs::stat(out, e) && !e.is_dir) return true;
    if (has_slash) return false;
    char bin[vfs::kMaxPath] = "/initrd/bin/";
    int n = 12;
    for (int i = 0; name[i] && n < vfs::kMaxPath - 1; ++i) bin[n++] = name[i];
    bin[n] = '\0';
    vfs::resolve("/", bin, out);
    return vfs::stat(out, e) && !e.is_dir;
}

// Програми, запущені у фоні ("paint &"): термінал лишається вільним.

void reap_background() {
    for (auto*& p : g_background) {
        if (!p || !p->finished) continue;
        console.show_cursor(false);
        console.set_color({255, 190, 80});
        console.print("\n[").print(p->name);
        if (p->exit_code < 0) console.print(" was stopped after a crash]\n");
        else if (p->exit_code) console.print(" exited with code ").dec(uint64_t(p->exit_code)).print("]\n");
        else console.print(" finished]\n");
        console.set_color(kText);
        delete p;
        p = nullptr;
        prompt();
        for (int i = 0; i < int(g_len); ++i) console.print(g_line[i]);   // недонабраний рядок — назад
    }
}

bool run_program(const char* full_line) {
    // "назва аргументи &" — запустити у фоні.
    char line[kMaxLine + 1];
    int len = 0;
    while (full_line[len] && len < int(kMaxLine)) { line[len] = full_line[len]; ++len; }
    line[len] = '\0';
    bool background = false;
    while (len > 0 && line[len - 1] == ' ') line[--len] = '\0';
    if (len > 0 && line[len - 1] == '&') {
        background = true;
        line[--len] = '\0';
        while (len > 0 && line[len - 1] == ' ') line[--len] = '\0';
    }

    char name[vfs::kMaxPath];
    int n = 0;
    while (line[n] && line[n] != ' ' && n < vfs::kMaxPath - 1) { name[n] = line[n]; ++n; }
    name[n] = '\0';
    char path[vfs::kMaxPath];
    if (!find_program(name, path)) return false;

    const char* error = nullptr;
    proc::Process* p = proc::spawn(path, line, g_cwd, error);
    if (!p) {
        console.set_color({255, 90, 90});
        console.print(name).print(": ").print(error).print('\n');
        console.set_color(kText);
        return true;
    }
    if (background) {
        for (auto*& slot : g_background) {
            if (slot) continue;
            slot = p;
            console.print("[").print(p->name).print(" started in the background, thread ")
                   .dec(p->thread->id).print("]\n");
            return true;
        }
        console.print("Too many background programs; this one runs in the foreground.\n");
    }
    keyboard::take_interrupt();           // старі натискання Ctrl+C не рахуються
    console.show_cursor(false);
    cur()->foreground = p;
    bool interrupted = false;
    while (!p->finished) {                // поки програма працює, клавіатура — її
        // Програма відкрила вікно — далі вона живе у своєму вікні, а термінал звільняємо.
        if (p->window) {
            for (auto*& slot : g_background) {
                if (slot) continue;
                slot = p;
                console.print("[").print(p->name).print(" runs in its window, thread ")
                       .dec(p->thread->id).print("]\n");
                cur()->foreground = nullptr;
                return true;
            }
        }
        // Ctrl+C — лише якщо натиснули в цьому терміналі.
        if (gui::desktop.focused() == cur()->window && keyboard::take_interrupt() && !interrupted) {
            interrupted = true;
            sched::kill(p->thread->id);
            p->exit_code = 130;
        }
        sched::reap_dead();               // звільнить пам'ять програми, щойно вона завершиться
        sched::sleep_ms(20);
    }
    cur()->foreground = nullptr;
    if (interrupted) console.print("^C\n");
    if (p->exit_code != 0) {
        console.set_color({255, 190, 80});
        if (p->exit_code < 0) console.print("[").print(p->name).print(" was stopped after a crash]\n");
        else console.print("[").print(p->name).print(" exited with code ").dec(uint64_t(p->exit_code)).print("]\n");
        console.set_color(kText);
    }
    delete p;
    return true;
}

void cmd_battery() {
    if (!acpi::ready()) { console.print("ACPI: ").print(acpi::status()).print('\n'); return; }
    uint16_t ecd, ecc;
    const bool ec = acpi::ec_info(ecd, ecc);
    console.print("Embedded Controller: ").print(ec ? "OK" : "not found").print(" (ports ")
           .hex(ecd, 2).print('/').hex(ecc, 2).print(")\n");
    acpi::Battery b;
    if (!acpi::battery(b)) {
        console.print("No battery found");
        if (b.on_ac) console.print(" (running on AC power)");
        console.print(".\n");
        return;
    }
    console.print("Battery: ").dec(b.percent).print("%  ")
           .print(b.charging ? "charging" : b.discharging ? "discharging" : "full / idle")
           .print(b.on_ac ? ", AC adapter connected\n" : ", on battery\n");
    const char* u = b.units_mw ? "mWh" : "mAh";
    console.print("  remaining ").dec(b.remaining).print(' ').print(u).print(" of ").dec(b.full).print(' ').print(u);
    if (b.rate) console.print(", rate ").dec(b.rate).print(b.units_mw ? " mW" : " mA");
    console.print('\n');
    if (b.design && b.full <= b.design)   // старіння: скільки ємності лишилось від заводської
        console.print("  battery health ").dec(uint64_t(b.full) * 100 / b.design).print("% of design (")
               .dec(b.design).print(' ').print(u).print(")\n");
    if (b.minutes_left) console.print("  about ").dec(b.minutes_left / 60).print("h ").dec(b.minutes_left % 60, 2).print("m left\n");
    if (b.critical) console.print("  CRITICAL: plug in the charger!\n");
}

// ---- Мережа ---------------------------------------------------------------------------
void print_ip(uint32_t ip) { char b[16]; net::format_ip(ip, b); console.print(b); }

void cmd_net() {
    const net::Config c = net::config();
    if (!c.device) { console.print("Network: no supported network device found.\n"); return; }
    console.print("Network device: ").print(c.driver).print("  MAC ");
    for (int i = 0; i < 6; ++i) { console.hex(c.mac[i], 2); if (i < 5) console.print(':'); }
    console.print("\n  link: ").print(c.link ? "up" : "down").print('\n');
    if (!c.configured) { console.print("  waiting for an address from DHCP...\n"); return; }
    console.print("  address "); print_ip(c.ip);
    console.print("  mask "); print_ip(c.mask);
    console.print("\n  gateway "); print_ip(c.gateway);
    console.print("  DNS "); print_ip(c.dns);
    console.print('\n');
}

void cmd_sdcard() {
    const sdhci::Info s = sdhci::info();
    if (!s.controller) return;
    console.print("SD card reader ").hex(s.pci_id & 0xFFFF, 4).print(':').hex(s.pci_id >> 16, 4).print(": ");
    if (!s.card) { console.print(s.problem ? s.problem : "no card").print('\n'); return; }
    console.print(s.high_capacity ? "SDHC card, " : "SD card, ").dec(s.sectors / 2048).print(" MB");
    if (s.mount[0]) console.print(", /").print(s.mount);
    console.print('\n');
}

void cmd_sound() {
    const hda::Info i = hda::info();
    if (!i.controller) { console.print("Sound: no HD Audio controller found.\n"); return; }
    console.print("Sound: HD Audio controller ").hex(i.pci_id & 0xFFFF, 4).print(':').hex(i.pci_id >> 16, 4);
    if (i.codec_id) {
        console.print(", codec ").hex(i.codec_id >> 16, 4).print(':').hex(i.codec_id & 0xFFFF, 4);
        if ((i.codec_id >> 16) == 0x14F1) console.print(" (Conexant)");
        else if ((i.codec_id >> 16) == 0x10EC) console.print(" (Realtek)");
        else if ((i.codec_id >> 16) == 0x1AF4) console.print(" (QEMU)");
    }
    console.print('\n');
    if (!i.ready) { console.print("  not working: ").print(i.problem ? i.problem : "?").print('\n'); return; }
    console.print("  outputs: ").print(i.out_desc).print("\n  microphone: ").print(i.can_record ? (i.in_desc[0] ? i.in_desc : "yes") : "not found")
           .print(i.can_record ? "  (rec FILE.wav to record)" : "").print("\n  volume ").dec(uint64_t(hda::volume())).print('%');
    if (hda::muted()) console.print(" (muted)");
    console.print("  (volume N to change, beep to test)\n");
    const acpi::HotkeyInfo hk = acpi::hotkey_info();
    console.print("  volume keys: ");
    if (!hk.found) console.print("not supported on this computer\n");
    else {
        console.print(hk.init_ok ? "working\n" : "found, but could not be enabled\n");
    }
}

void cmd_volume(const char* arg) {
    if (arg[0]) {
        bool ok = false;
        const unsigned v = unsigned(parse_number(arg, ok));
        if (!ok || v > 100) { console.print("Usage: volume 0..100\n"); return; }
        hda::set_volume(int(v));
    }
    console.print("Volume: ").dec(uint64_t(hda::volume())).print("%\n");
}

void cmd_beep(const char* arg) {
    if (!hda::ready()) { console.print("No sound (see 'sound').\n"); return; }
    int hz = 440, ms = 400;
    if (arg[0]) {
        char first[16]; int n = 0;
        while (arg[n] && arg[n] != ' ' && n < 15) { first[n] = arg[n]; ++n; }
        first[n] = 0;
        bool ok = false;
        hz = int(parse_number(first, ok));
        const char* sp = arg + n;
        while (*sp == ' ') ++sp;
        if (*sp) { bool ok2 = false; ms = int(parse_number(sp, ok2)); if (!ok2) ms = 400; }
        if (!ok || hz < 20 || hz > 20000) { console.print("Usage: beep [HZ [MS]]\n"); return; }
        if (ms > 5000) ms = 5000;
    }
    hda::beep(hz, ms);
}

void cmd_ping(const char* arg) {
    if (!arg[0]) { console.print("Usage: ping HOST\n"); return; }
    uint32_t ip;
    if (!net::resolve(arg, ip)) { console.print("ping: cannot find ").print(arg).print('\n'); return; }
    console.print("PING ").print(arg).print(" (");
    print_ip(ip);
    console.print(")\n");
    int ok = 0;
    for (uint16_t seq = 1; seq <= 4; ++seq) {
        uint32_t rtt = 0;
        if (net::ping(ip, seq, rtt, 2000)) { ++ok; console.print("  reply seq=").dec(seq).print(" time=").dec(rtt).print(" ms\n"); }
        else console.print("  seq=").dec(seq).print(": no reply\n");
        console.flush();
        if (seq < 4) sched::sleep_ms(500);
    }
    console.print("  ").dec(uint64_t(ok)).print(" of 4 replies\n");
}

void cmd_dns(const char* arg) {
    if (!arg[0]) { console.print("Usage: dns NAME\n"); return; }
    uint32_t ip;
    if (!net::resolve(arg, ip)) { console.print("dns: no answer for ").print(arg).print('\n'); return; }
    console.print(arg).print(" = ");
    print_ip(ip);
    console.print('\n');
}

// http HOST [PATH] [PORT] — завантажити сторінку і показати початок відповіді.
void cmd_http(const char* arg) {
    char host[128], path[128] = "/";
    uint16_t port = 80;
    int i = 0;
    while (arg[i] && arg[i] != ' ' && i < 127) { host[i] = arg[i]; ++i; }
    host[i] = 0;
    if (!host[0]) { console.print("Usage: http HOST [PATH] [PORT]\n"); return; }
    while (arg[i] == ' ') ++i;
    if (arg[i] == '/') { int k = 0; while (arg[i] && arg[i] != ' ' && k < 127) path[k++] = arg[i++]; path[k] = 0; }
    while (arg[i] == ' ') ++i;
    if (arg[i] >= '0' && arg[i] <= '9') { unsigned v = 0; while (arg[i] >= '0' && arg[i] <= '9') v = v * 10 + unsigned(arg[i++] - '0'); port = uint16_t(v); }

    uint32_t ip;
    if (!net::resolve(host, ip)) { console.print("http: cannot find ").print(host).print('\n'); return; }
    console.print("Connecting to "); print_ip(ip); console.print(':').dec(port).print("...\n");
    console.flush();
    const int s = net::tcp_connect(ip, port, 5000);
    if (s < 0) { console.print("http: connection failed\n"); return; }
    char req[400];
    int n = 0;
    auto add = [&](const char* t) { while (*t && n < 399) req[n++] = *t++; };
    add("GET "); add(path); add(" HTTP/1.0\r\nHost: "); add(host);
    add("\r\nUser-Agent: Zoria/" ZORIA_VERSION "\r\nConnection: close\r\n\r\n");
    net::tcp_send(s, req, uint64_t(n));
    char buf[512];
    uint64_t total = 0, shown = 0;
    for (;;) {
        const int64_t got = net::tcp_recv(s, buf, sizeof(buf), 8000);
        if (got <= 0) break;
        for (int64_t k = 0; k < got && shown < 1200; ++k, ++shown) {
            const char c = buf[k];
            if (c == '\n' || (c >= ' ' && c <= '~') || (c & 0x80)) console.print(c);
        }
        total += uint64_t(got);
    }
    net::tcp_close(s);
    console.print("\n[received ").dec(total).print(" bytes]\n");
}

void cmd_cpu(const char* arg) {
    if (equals(arg, "auto")) cpufreq::set_mode(cpufreq::Mode::Auto);
    else if (equals(arg, "fast")) cpufreq::set_mode(cpufreq::Mode::Fast);
    else if (equals(arg, "slow")) cpufreq::set_mode(cpufreq::Mode::Slow);
    else if (arg[0]) { console.print("Usage: cpu [auto|fast|slow]\n"); return; }
    console.print("Cores working: ").dec(smp::count());
    if (smp::count() > 1) {
        console.print(" (core 2: busy ").dec(smp::busy_percent(1)).print("% now, ")
               .dec(smp::work_seconds(1)).print(" s of work since start)");
    } else if (smp::problem()) console.print(" (").print(smp::problem()).print(")");
    console.print('\n');
    const cpufreq::Info i = cpufreq::info();
    if (!i.available) { console.print("CPU speed control: ").print(i.note).print('\n'); return; }
    console.print("CPU now ").dec(cpufreq::current_mhz()).print(" MHz, mode ")
           .print(i.mode == cpufreq::Mode::Auto ? "auto" : i.mode == cpufreq::Mode::Fast ? "fast" : "slow")
           .print("\n  speeds:");
    for (int k = 0; k < i.count; ++k) {
        console.print(' ');
        if (k == i.current) console.set_color(kAccent);
        console.dec(i.mhz[k]);
        console.set_color(kText);
    }
    console.print(" MHz\n  auto: full speed under load, slows down when idle\n");
}

void cmd_brightness(const char* arg) {
    if (power::backlight_method() == power::Backlight::None) {
        console.print("Backlight control is not available on this computer.\n");
        return;
    }
    if (arg[0]) {
        bool ok = false;
        const unsigned v = unsigned(parse_number(arg, ok));
        if (!ok || v < 5 || v > 100) { console.print("Usage: brightness 5..100 | info | levels\n"); return; }
        if (!power::set_brightness(v)) console.print("Could not change the brightness.\n");
    }
    console.print("Brightness ").dec(power::brightness()).print("% (").print(power::backlight_method_name()).print(")");
    if (power::dimmed()) console.print(", dimmed");
    console.print('\n');
}

void execute(const char* line) {
    while (*line == ' ' || *line == '\t') ++line;   // пробіли на початку не заважають
    if (line[0] == '\0') return;
    if (oshell::handles(line)) { oshell::run(line, g_cwd); return; }   // таблиці об'єктів через "|"
    const char* args;
    if (equals(line, "help"))         cmd_help();
    else if (equals(line, "clear"))   console.clear();
    else if (equals(line, "exit") || equals(line, "logout")) {       // як у Linux: закрити цей термінал
        if (State* st = cur(); st && st->window) { apps::close_terminal(st->window); for (;;) sched::sleep_ms(1000); }
        console.print("exit: this shell has no window to close\n");
    }
    else if (equals(line, "info"))    sysinfo::print();
    else if (equals(line, "pci")) {
        const unsigned n = pci::print_all_devices(); // спершу список, потім підсумок
        console.print("Total: ").dec(n).print(" devices\n");
    }
    else if (equals(line, "time"))    cmd_time();
    else if (equals(line, "uptime"))  cmd_uptime();
    else if (equals(line, "fetch") || equals(line, "fastfetch") || equals(line, "neofetch")) cmd_fetch();
    else if ((args = match(line, "echo"))) cmd_echo(args);
    else if ((args = match(line, "ls")))  cmd_ls(args);
    else if ((args = match(line, "sum"))) cmd_sum(args);
    else if ((args = match(line, "cd")))  cmd_cd(args);
    else if ((args = match(line, "cat"))) cmd_cat(args);
    else if ((args = match(line, "mkdir"))) cmd_mkdir(args);
    else if ((args = match(line, "touch"))) cmd_touch(args);
    else if ((args = match(line, "rm")))  cmd_rm(args);
    else if ((args = match(line, "cp")))  cmd_cp(args);
    else if (equals(line, "df"))      cmd_df();
    else if ((args = match(line, "format"))) cmd_format(args);
    else if (match(line, "gpu")) { gm45::print_report(); gpu::report(); }
    else if ((args = match(line, "install"))) cmd_install(args);
    else if (equals(line, "pwd"))     console.print(g_cwd).print('\n');
    else if (equals(line, "disks"))   { storage::print_disks(); cmd_sdcard(); }
    else if (equals(line, "ps"))      cmd_ps();
    else if ((args = match(line, "perms"))) cmd_perms(args);
    else if ((args = match(line, "update"))) cmd_update(args);
    else if ((args = match(line, "kill"))) cmd_kill(args);
    else if (equals(line, "sysmon"))  gui::desktop.toggle(apps::sysmon());
    else if (equals(line, "mem"))     cmd_mem();
    else if (equals(line, "reboot"))  cmd_reboot();
    else if (equals(line, "poweroff")) { console.print("Powering off...\n"); console.flush(); timer::sleep_ms(300); acpi::poweroff(); }
    else if (equals(line, "battery")) cmd_battery();
    else if ((args = match(line, "cpu"))) cmd_cpu(args);
    else if (equals(line, "usb"))     usb::print_status();
    else if ((args = match(line, "eject"))) {                    // eject [usb0|sd0]: безпечно вийняти
        while (*args == ' ' || *args == '/') ++args;
        static const char* const all[5] = {"usb0", "usb1", "usb2", "usb3", "sd0"};
        int done = 0;
        for (const char* m : all) {
            int k = 0;
            while (args[k] && m[k] && args[k] == m[k]) ++k;
            if (args[0] && m[k]) continue;                           // не той носій
            if (apps::storage_eject(m)) { console.print("/").print(m).print(": saved, you can remove it now.\n"); ++done; }
        }
        if (!done) console.print("Nothing to eject. Usage: eject [usb0|sd0]\n");
    }
    else if (equals(line, "wifi"))    wifi::print_log();
    else if (equals(line, "wifi scan")) { wifi::request_scan(); console.print("Scanning... run 'wifi' in a few seconds.\n"); }
    else if (equals(line, "net"))     cmd_net();
    else if (equals(line, "sound"))   cmd_sound();
    else if (equals(line, "suspend")) { console.print("Going to sleep. Press the power button to wake up.\n"); console.flush(); apps::sleep_now(); }
    else if (equals(line, "lid"))     console.print("Sleep when the lid closes: ").print(apps::lid_sleep() ? "on" : "off").print("  (lid on / lid off)\n");
    else if (equals(line, "lid on"))  { apps::set_lid_sleep(true); console.print("Closing the lid will put Zoria to sleep.\n"); }
    else if (equals(line, "lid off")) { apps::set_lid_sleep(false); console.print("Closing the lid does nothing.\n"); }
    else if (equals(line, "volume"))  cmd_volume("");
    else if ((args = match(line, "volume"))) cmd_volume(args);
    else if (equals(line, "beep"))    cmd_beep("");
    else if ((args = match(line, "beep"))) cmd_beep(args);
    else if ((args = match(line, "ping"))) cmd_ping(args);
    else if ((args = match(line, "dns")))  cmd_dns(args);
    else if ((args = match(line, "http"))) cmd_http(args);
    else if ((args = match(line, "brightness"))) cmd_brightness(args);
    else if (run_program(line)) {}
    else {
        console.set_color({255, 120, 120});
        console.print("Unknown command: ").print(line).print("  (type 'help', programs: ls /initrd/bin)\n");
        console.set_color(kText);
    }
}

const char* history_entry(int pos) { // pos >= 1
    return g_history[(g_hist_count - pos) % kHistory];
}

void replace_line(const char* text);

void remember(const char* line) {
    if (!line[0]) return;
    if (g_hist_count && equals(history_entry(1), line)) return; // не дублюємо однакові підряд
    char* slot = g_history[g_hist_count % kHistory];
    unsigned i = 0;
    for (; line[i] && i < kMaxLine; ++i) slot[i] = line[i];
    slot[i] = '\0';
    ++g_hist_count;
}

void history_step(bool older) {
    const int available = g_hist_count < kHistory ? g_hist_count : kHistory;
    if (g_hist_pos == 0) { g_line[g_len] = '\0'; for (unsigned i = 0; i <= g_len; ++i) g_draft[i] = g_line[i]; }
    int pos = g_hist_pos + (older ? 1 : -1);
    if (pos < 0 || pos > available) return;
    g_hist_pos = pos;
    replace_line(pos == 0 ? g_draft : history_entry(pos));
}

// ---- Автодоповнення (Tab) -------------------------------------------------------
constexpr const char* kCommands[] = {
    "help", "clear", "info", "sum", "sysmon", "mem", "ls", "cd", "cat", "pwd", "disks", "ps", "kill",
    "time", "uptime", "fetch", "echo", "exit", "reboot", "pci", "poweroff", "battery", "cpu", "brightness", "usb", "eject", "wifi", "net", "ping", "dns", "http", "sound", "volume", "beep", "suspend", "lid",
    "mkdir", "touch", "rm", "cp", "df", "format", "install", "gpu",
};


char lower(char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; }

bool has_prefix(const char* s, const char* prefix) {
    for (; *prefix; ++prefix, ++s) if (lower(*s) != lower(*prefix)) return false;
    return true;
}

void add_match(const char* name, bool is_dir) {
    if (g_match_count >= kMaxMatches || !has_prefix(name, g_match_prefix)) return;
    Match& m = g_matches[g_match_count++];
    int i = 0;
    for (; name[i] && i < vfs::kMaxName - 1; ++i) m.name[i] = name[i];
    m.name[i] = '\0';
    m.is_dir = is_dir;
}

void insert_text(const char* text) {
    for (; *text && g_len < kMaxLine; ++text) {
        g_line[g_len++] = *text;
        console.print(*text);
    }
}

void complete() {
    console.show_cursor(false);
    g_line[g_len] = '\0';

    // Слово, яке доповнюємо: усе після останнього пробілу.
    unsigned word = g_len;
    while (word > 0 && g_line[word - 1] != ' ') --word;
    const bool is_command = true && [&] { for (unsigned i = 0; i < word; ++i) if (g_line[i] != ' ') return false; return true; }();

    g_match_count = 0;
    const char* typed;            // частина, яку вже набрано в імені
    if (is_command) {
        typed = g_line + word;
        g_match_prefix = typed;
        for (const char* c : kCommands) add_match(c, false);
        // Програми: з /initrd/bin і з поточної теки (як "./назва" у Linux, але без "./").
        auto add_unique = [](const vfs::Entry& e, void*) {
            for (int m = 0; m < g_match_count; ++m) if (equals(g_matches[m].name, e.name)) return;
            add_match(e.name, e.is_dir);
        };
        vfs::list("/initrd/bin", add_unique, nullptr);
        if (typed[0]) vfs::list(g_cwd, add_unique, nullptr);   // файли теки — лише коли щось набрано
    } else {
        // Шлях: тека — до останнього '/', ім'я — після.
        const char* token = g_line + word;
        const char* slash = nullptr;
        for (const char* p = token; *p; ++p) if (*p == '/') slash = p;
        char dir_part[vfs::kMaxPath] = "";
        if (slash) {
            int n = 0;
            for (const char* p = token; p <= slash && n < vfs::kMaxPath - 1; ++p) dir_part[n++] = *p;
            dir_part[n] = '\0';
            typed = slash + 1;
        } else {
            typed = token;
        }
        char dir[vfs::kMaxPath];
        vfs::resolve(g_cwd, dir_part[0] ? dir_part : ".", dir);
        g_match_prefix = typed;
        vfs::list(dir, [](const vfs::Entry& e, void*) { add_match(e.name, e.is_dir); }, nullptr);
    }

    unsigned typed_len = 0;
    while (typed[typed_len]) ++typed_len;

    if (g_match_count == 1) {
        insert_text(g_matches[0].name + typed_len);
        insert_text(g_matches[0].is_dir ? "/" : " ");
    } else if (g_match_count > 1) {
        // Спільний початок усіх варіантів.
        unsigned common = 0;
        for (;; ++common) {
            const char c = g_matches[0].name[common];
            bool all = c != '\0';
            for (int m = 1; m < g_match_count && all; ++m) if (lower(g_matches[m].name[common]) != lower(c)) all = false;
            if (!all) break;
        }
        if (common > typed_len) {
            char ext[vfs::kMaxName];
            unsigned n = 0;
            for (unsigned i = typed_len; i < common && n < vfs::kMaxName - 1; ++i) ext[n++] = g_matches[0].name[i];
            ext[n] = '\0';
            insert_text(ext);
        } else {
            // Нічого дописати — показуємо варіанти і повторюємо рядок.
            console.print('\n');
            for (int m = 0; m < g_match_count; ++m) {
                console.set_color(g_matches[m].is_dir ? kAccent : kText);
                console.print(g_matches[m].name).print(g_matches[m].is_dir ? "/  " : "  ");
            }
            console.set_color(kText);
            console.print('\n');
            prompt();
            console.show_cursor(false);
            for (unsigned i = 0; i < g_len; ++i) console.print(g_line[i]);
        }
    }
    console.show_cursor(true);
}

void replace_line(const char* text) {
    console.show_cursor(false);
    for (unsigned i = 0; i < g_len; ++i)                 // по одному стиранню на літеру, не на байт
        if ((static_cast<unsigned char>(g_line[i]) & 0xC0) != 0x80) console.backspace();
    g_len = 0;
    for (; text[g_len] && g_len < kMaxLine; ++g_len) {
        g_line[g_len] = text[g_len];
        console.print(text[g_len]);
    }
    console.show_cursor(true);
}

} // namespace

void welcome() {
    console.set_color(kAccent);
    console.print("Zoria OS v" ZORIA_VERSION ". Type 'help' for commands.\n\n");
    prompt();
}

void on_key(int key) {
    if (key == keyboard::KeyUp || key == keyboard::KeyDown) { history_step(key == keyboard::KeyUp); return; }
    if (key >= 0x400) {                         // кирилиця з української розкладки — у рядок як UTF-8
        char u[4];
        const int n = keyboard::utf8_encode(key, u);
        if (g_len + n > kMaxLine) return;
        console.show_cursor(false);
        g_hist_pos = 0;
        for (int i = 0; i < n; ++i) { g_line[g_len++] = u[i]; console.print(u[i]); }
        console.show_cursor(true);
        return;
    }
    if (key > 0xFF) return; // стрілки вліво/вправо поки ігноруємо
    if (key == '\t') { complete(); return; }

    const char c = static_cast<char>(key);
    console.show_cursor(false);

    if (c == '\n') {
        console.print('\n');
        while (g_len && g_line[g_len - 1] == ' ') --g_len;   // пробіли в кінці не враховуємо
        g_line[g_len] = '\0';
        if (g_confirm_disk >= 0) {                          // відповідь на "Type YES"
            if (g_confirm_install) finish_install(g_line);
            else finish_format(g_line);
            g_len = 0;
            prompt();
            return;
        }
        remember(g_line);
        g_hist_pos = 0;
        execute(g_line);
        g_len = 0;
        if (g_confirm_disk < 0) prompt();   // інакше чекаємо відповіді на питання
        else console.show_cursor(true);
        return;
    }
    g_hist_pos = 0; // будь-яке редагування — це вже нова команда
    if (c == '\b') {
        if (g_len) {                                // стерти цілу літеру (UTF-8 — кілька байтів)
            while (g_len > 1 && (static_cast<unsigned char>(g_line[g_len - 1]) & 0xC0) == 0x80) --g_len;
            --g_len;
            console.backspace();
        }
    } else if (c >= ' ' && c <= '~' && g_len < kMaxLine) {
        g_line[g_len++] = c;
        console.print(c);
    }
    console.show_cursor(true);
}

namespace {

void shell_thread(void* arg) {
    State* st = static_cast<State*>(arg);
    sched::current()->shell = st;
    if (!st->greeted) { st->greeted = true; welcome(); }
    for (;;) {
        int key;
        // Клавіші — цій оболонці, лише коли у фокусі її вікно.
        while (gui::desktop.focused() == st->window && (key = keyboard::get_char()) >= 0) on_key(key);
        reap_background();
        sched::sleep_ms(10); // немає клавіш — віддаємо процесор іншим
    }
}

void spawn_for(State* st);

void respawn_after_crash() {
    State* st = cur();
    if (!st) return;
    st->len = 0;
    console.print("Restarting the shell...\n");
    spawn_for(st);
    prompt();
}

void spawn_for(State* st) {
    IrqGuard guard;   // поля мають бути заповнені до першого запуску потоку
    sched::Thread* t = sched::spawn("shell", shell_thread, st);
    if (!t) return;
    t->con = st->con;
    t->terminal = st->window;
    t->shell = st;
    t->on_crash = respawn_after_crash;
    st->thread = t;
}

constexpr int kMaxShells = 8;
State* g_shells[kMaxShells] = {};

} // namespace

void open(Console* con, void* window) {
    State* st = new State{};
    st->con = con;
    vfs::Entry home;
    if (vfs::stat("/home", home) && home.is_dir) { const char* h = "/home"; for (int i = 0; i < 6; ++i) st->cwd[i] = h[i]; }
    st->window = window;
    {
        IrqGuard guard;
        for (auto*& slot : g_shells) if (!slot) { slot = st; break; }
    }
    spawn_for(st);
}

void close(void* window) {
    State* st = nullptr;
    {
        IrqGuard guard;
        for (auto*& slot : g_shells) if (slot && slot->window == window) { st = slot; slot = nullptr; break; }
    }
    if (!st) return;
    if (st->thread) {
        st->thread->on_crash = nullptr;   // kill викликає on_crash — перезапуск тут не потрібен
        sched::kill(st->thread->id);
    }
    if (st->foreground && !st->foreground->finished) sched::kill(st->foreground->thread->id);
    // Фонові програми живуть далі, але друкувати їм більше нікуди: віддаємо "сиротинцю".
    for (auto* p : st->background) {
        if (!p) continue;
        { IrqGuard guard; if (!p->finished) { p->thread->con = nullptr; p->thread->terminal = nullptr; } }
        adopt_orphan(p);
    }
    if (st->foreground) adopt_orphan(st->foreground);
    delete st;
}

void reboot() { cmd_reboot(); }

bool spawn_detached(const char* path, const char* args, const char* cwd) {
    const char* error = nullptr;
    proc::Process* p = proc::spawn(path, args, cwd, error);
    if (!p) return false;
    {
        IrqGuard guard;   // без терміналу: друкувати в журнал, клавіатура — лише через вікно
        p->thread->con = nullptr;
        p->thread->terminal = nullptr;
    }
    adopt_orphan(p);
    return true;
}

void boot_update_thread(void*) { boot_update_impl(); }

bool launch(const char* name) {
    char path[vfs::kMaxPath];
    if (!find_program(name, path)) return false;
    return spawn_detached(path, name, "/initrd");
}

void reap_orphans() {
    for (auto*& p : g_orphans) {
        proc::Process* done = nullptr;
        { IrqGuard guard; if (p && p->finished) { done = p; p = nullptr; } }
        delete done;
    }
}



} // namespace shell
