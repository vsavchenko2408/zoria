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

namespace shell {

namespace {

constexpr unsigned kMaxLine = 120;
char g_line[kMaxLine + 1];
unsigned g_len = 0;
// Історія команд: стрілка вгору — старіші, вниз — новіші.
constexpr int kHistory = 32;
char g_history[kHistory][kMaxLine + 1];
int g_hist_count = 0;   // скільки збережено (до kHistory)
int g_hist_pos = 0;     // 0 = нова команда, 1 = остання, 2 = передостання...
char g_draft[kMaxLine + 1]; // що було набрано до гортання історії
char g_cwd[vfs::kMaxPath] = "/initrd"; // поточна тека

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

void cmd_help() {
    console.set_color(kAccent);
    console.print("Commands:\n");
    console.set_color(kText);
    console.print("  help      this list\n")
           .print("  clear     clear the screen\n")
           .print("  info      CPU, memory, screen\n")
           .print("  modes     video modes the video BIOS supports\n")
           .print("  gpu       Intel GM45 video controller state\n")
           .print("  native    check GM45 native mode (auto at boot)\n")
           .print("  sysmon    show/hide the System monitor window\n")
           .print("  mouse     mouse driver statistics\n")
           .print("  ls [dir]  list files      cd DIR   change folder\n")
           .print("  cat FILE  print a file    pwd      current folder\n")
           .print("  disks     SATA disks, partitions, file systems\n")
           .print("  crc FILE  CRC32 checksum (same as Linux 'crc32')\n")
           .print("  ps        list threads and their CPU usage\n")
           .print("  demo      open a window with 3 worker threads\n")
           .print("  kill N    stop thread number N\n")
           .print("  pci       list PCI devices\n")
           .print("  time      local date and time (Denmark) and UTC\n")
           .print("  uptime    time since boot\n")
           .print("  echo X    print X\n")
           .print("  mem       physical memory and heap usage\n")
           .print("  memtest   stress-test new/delete\n")
           .print("  crash     test: divide by zero -> kernel panic\n")
           .print("  pagefault test: read an unmapped address\n")
           .print("  reboot    restart the computer\n")
           .print("Up/Down: command history.  Tab: complete commands and file names.\n");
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

void cmd_uptime() {
    const uint64_t s = timer::ticks() / timer::kHz;
    console.dec(s / 3600).print("h ").dec(s / 60 % 60).print("m ").dec(s % 60).print("s  (")
           .dec(timer::ticks()).print(" ticks)\n");
}

[[noreturn]] void cmd_reboot() {
    console.print("Rebooting...\n");
    timer::sleep_ms(300);
    // Попросити контролер клавіатури "смикнути" лінію RESET процесора.
    for (int i = 0; i < 1000 && (io::inb(0x64) & 0x02); ++i) {}
    io::outb(0x64, 0xFE);
    // Запасний варіант: регістр скидання чипсета (порт 0xCF9).
    io::outb(0xCF9, 0x06);
    io::halt_forever();
}

void cmd_crash() {
    console.print("Dividing by zero in thread '").print(sched::current()->name).print("'...\n");
    volatile int zero = 0;
    volatile int x = 42 / zero;
    (void)x;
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

// Простий псевдовипадковий генератор (xorshift) — для тесту.
uint64_t g_rng = 0x9E3779B97F4A7C15ull;
uint64_t rnd() { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return g_rng; }

// Тестовий клас: перевіряємо, що new викликає конструктор, а delete — деструктор.
struct Probe {
    static inline int alive = 0;
    uint64_t value;
    explicit Probe(uint64_t v) : value(v) { ++alive; }
    ~Probe() { --alive; }
};

void cmd_memtest() {
    constexpr int kCount = 2000;
    const uint64_t pages_before = pmm::used_pages();
    console.print("Allocating ").dec(kCount).print(" blocks of random size...\n");

    auto** blocks = new uint8_t*[kCount];
    auto* sizes = new uint64_t[kCount];
    for (int i = 0; i < kCount; ++i) {
        sizes[i] = 1 + rnd() % 4000;
        blocks[i] = new uint8_t[sizes[i]];
        for (uint64_t j = 0; j < sizes[i]; ++j) blocks[i][j] = static_cast<uint8_t>(i + j);
    }
    cmd_mem();

    // Звільнити кожен другий, потім перевірити, що решта даних не пошкоджена.
    for (int i = 0; i < kCount; i += 2) { delete[] blocks[i]; blocks[i] = nullptr; }
    uint64_t errors = 0;
    for (int i = 1; i < kCount; i += 2)
        for (uint64_t j = 0; j < sizes[i]; ++j)
            if (blocks[i][j] != static_cast<uint8_t>(i + j)) ++errors;
    for (int i = 1; i < kCount; i += 2) delete[] blocks[i];
    delete[] sizes;
    delete[] blocks;

    Probe* p = new Probe(42);
    const bool ctor_ok = Probe::alive == 1 && p->value == 42;
    delete p;
    const bool dtor_ok = Probe::alive == 0;

    console.print("Data errors: ").dec(errors).print(", constructor: ").print(ctor_ok ? "ok" : "FAIL")
           .print(", destructor: ").print(dtor_ok ? "ok" : "FAIL").print('\n');
    cmd_mem();
    const auto h = heap::stats();
    console.set_color(errors == 0 && ctor_ok && dtor_ok && h.free_blocks == 1 ? Color{90, 220, 120} : Color{255, 90, 90});
    console.print(errors == 0 && h.free_blocks == 1 ? "PASS: all memory returned, free blocks merged into one\n"
                                                    : "FAIL\n");
    console.set_color(kText);
    (void)pages_before;
}

void cmd_pagefault() {
    const uint64_t addr = 0x0000123456789000ull;
    console.print("Address ").hex(addr, 16).print(" maps to physical ").hex(vmm::translate(addr))
           .print(" (0 = not mapped). Reading it...\n");
    volatile uint64_t v = *reinterpret_cast<volatile uint64_t*>(addr);
    (void)v;
}

void cmd_native() {
    // З v0.5 рідний режим вмикається автоматично під час завантаження.
    gm45::Mode m;
    gm45::switch_to_native(m); // якщо вже рідний — просто повідомить про це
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
            if (c == '\n' || (c >= ' ' && c <= '~')) console.print(c);
            else if (c == '\t') console.print("    ");
            else if (c != '\r') console.print('.');      // не-ASCII (наприклад, кирилиця) — поки крапкою
            last_newline = c == '\n';
        }
        offset += uint64_t(n);
        if (offset >= 256 * 1024) { console.print("\n[... file truncated at 256 KB ...]"); break; }
    }
    if (!last_newline) console.print('\n');
}

// CRC32 (той самий, що в zip і в команді crc32 у Linux) — щоб перевіряти, що файл прочитано без помилок.
void cmd_crc(const char* arg) {
    char path[vfs::kMaxPath];
    vfs::resolve(g_cwd, arg, path);
    vfs::Entry e;
    if (!*arg || !vfs::stat(path, e) || e.is_dir) { console.print("crc: no such file: ").print(path).print('\n'); return; }
    static uint8_t buf[16384];
    uint32_t crc = 0xFFFFFFFF;
    uint64_t offset = 0;
    const uint64_t start = timer::ticks();
    for (;;) {
        const int64_t n = vfs::read(path, offset, buf, sizeof(buf));
        if (n <= 0) break;
        for (int64_t i = 0; i < n; ++i) {
            crc ^= buf[i];
            for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
        }
        offset += uint64_t(n);
    }
    crc = ~crc;
    console.hex(crc, 8).print("  ").dec(offset).print(" bytes in ")
           .dec((timer::ticks() - start) * 1000 / timer::kHz).print(" ms\n");
}

void execute(const char* line) {
    if (line[0] == '\0') return;
    const char* args;
    if (equals(line, "help"))         cmd_help();
    else if (equals(line, "clear"))   console.clear();
    else if (equals(line, "info"))    sysinfo::print();
    else if (equals(line, "modes"))   sysinfo::print_video_modes();
    else if (equals(line, "pci")) {
        const unsigned n = pci::print_all_devices(); // спершу список, потім підсумок
        console.print("Total: ").dec(n).print(" devices\n");
    }
    else if (equals(line, "time"))    cmd_time();
    else if (equals(line, "uptime"))  cmd_uptime();
    else if ((args = match(line, "echo"))) console.print(args).print('\n');
    else if (equals(line, "gpu"))     gm45::print_report();
    else if (equals(line, "native"))  cmd_native();
    else if (equals(line, "mouse"))   console.print("Mouse IRQs: ").dec(mouse::irq_count()).print(", packets: ").dec(mouse::packet_count()).print('\n');
    else if ((args = match(line, "ls")))  cmd_ls(args);
    else if ((args = match(line, "cd")))  cmd_cd(args);
    else if ((args = match(line, "cat"))) cmd_cat(args);
    else if ((args = match(line, "crc"))) cmd_crc(args);
    else if (equals(line, "pwd"))     console.print(g_cwd).print('\n');
    else if (equals(line, "disks"))   storage::print_disks();
    else if (equals(line, "ps"))      cmd_ps();
    else if (equals(line, "demo"))    apps::open_thread_demo();
    else if ((args = match(line, "kill"))) cmd_kill(args);
    else if (equals(line, "sysmon"))  gui::desktop.toggle(apps::sysmon());
    else if (equals(line, "mem"))     cmd_mem();
    else if (equals(line, "memtest")) cmd_memtest();
    else if (equals(line, "pagefault")) cmd_pagefault();
    else if (equals(line, "crash"))   cmd_crash();
    else if (equals(line, "reboot"))  cmd_reboot();
    else {
        console.set_color({255, 120, 120});
        console.print("Unknown command: ").print(line).print("  (type 'help')\n");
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
    "help", "clear", "info", "modes", "gpu", "native", "sysmon", "mouse", "mem", "memtest",
    "crash", "pagefault", "ls", "cd", "cat", "pwd", "disks", "crc", "ps", "demo", "kill",
    "time", "uptime", "echo", "reboot", "pci",
};

constexpr int kMaxMatches = 64;
struct Match { char name[vfs::kMaxName]; bool is_dir; };
Match g_matches[kMaxMatches];
int g_match_count = 0;
const char* g_match_prefix = "";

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
    while (g_len) { console.backspace(); --g_len; }
    for (; text[g_len] && g_len < kMaxLine; ++g_len) {
        g_line[g_len] = text[g_len];
        console.print(text[g_len]);
    }
    console.show_cursor(true);
}

} // namespace

void start() {
    console.set_color(kAccent);
    console.print("Welcome to Zoria OS. Type 'help' for commands.\n\n");
    prompt();
}

void on_key(int key) {
    if (key == keyboard::KeyUp || key == keyboard::KeyDown) { history_step(key == keyboard::KeyUp); return; }
    if (key > 0xFF) return; // стрілки вліво/вправо поки ігноруємо
    if (key == '\t') { complete(); return; }

    const char c = static_cast<char>(key);
    console.show_cursor(false);

    if (c == '\n') {
        console.print('\n');
        while (g_len && g_line[g_len - 1] == ' ') --g_len;   // пробіли в кінці не враховуємо
        g_line[g_len] = '\0';
        remember(g_line);
        g_hist_pos = 0;
        execute(g_line);
        g_len = 0;
        prompt();
        return;
    }
    g_hist_pos = 0; // будь-яке редагування — це вже нова команда
    if (c == '\b') {
        if (g_len) { --g_len; console.backspace(); }
    } else if (c >= ' ' && c <= '~' && g_len < kMaxLine) {
        g_line[g_len++] = c;
        console.print(c);
    }
    console.show_cursor(true);
}

namespace {

void shell_thread(void*) {
    for (;;) {
        int key;
        while ((key = keyboard::get_char()) >= 0) on_key(key);
        sched::sleep_ms(10); // немає клавіш — віддаємо процесор іншим
    }
}

void respawn_after_crash() {
    g_len = 0;
    console.print("Restarting the shell...\n");
    spawn_thread();
    prompt();
}

} // namespace

void spawn_thread() {
    sched::Thread* t = sched::spawn("shell", shell_thread);
    if (t) t->on_crash = respawn_after_crash;
}

} // namespace shell
