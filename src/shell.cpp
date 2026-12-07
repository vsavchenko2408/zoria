#include "shell.hpp"
#include "console.hpp"
#include "keyboard.hpp"
#include "pci.hpp"
#include "rtc.hpp"
#include "sysinfo.hpp"
#include "timer.hpp"
#include "io.hpp"

namespace shell {

namespace {

constexpr unsigned kMaxLine = 120;
char g_line[kMaxLine + 1];
unsigned g_len = 0;
char g_prev[kMaxLine + 1]; // попередня команда (стрілка вгору)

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
    console.print("zoria> ");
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
           .print("  pci       list PCI devices\n")
           .print("  time      date and time from the RTC clock\n")
           .print("  uptime    time since boot\n")
           .print("  echo X    print X\n")
           .print("  crash     test: divide by zero -> kernel panic\n")
           .print("  reboot    restart the computer\n")
           .print("Up arrow repeats the last command.\n");
}

void cmd_time() {
    const auto t = rtc::now();
    console.dec(t.year).print('-').dec(t.month, 2).print('-').dec(t.day, 2).print("  ")
           .dec(t.hour, 2).print(':').dec(t.minute, 2).print(':').dec(t.second, 2).print('\n');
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
    console.print("Dividing by zero...\n");
    volatile int zero = 0;
    volatile int x = 42 / zero;
    (void)x;
}

void execute(const char* line) {
    if (line[0] == '\0') return;
    const char* args;
    if (equals(line, "help"))         cmd_help();
    else if (equals(line, "clear"))   console.clear();
    else if (equals(line, "info"))    sysinfo::print();
    else if (equals(line, "modes"))   sysinfo::print_video_modes();
    else if (equals(line, "pci"))     console.print("\nTotal: ").dec(pci::print_all_devices()).print('\n');
    else if (equals(line, "time"))    cmd_time();
    else if (equals(line, "uptime"))  cmd_uptime();
    else if ((args = match(line, "echo"))) console.print(args).print('\n');
    else if (equals(line, "crash"))   cmd_crash();
    else if (equals(line, "reboot"))  cmd_reboot();
    else {
        console.set_color({255, 120, 120});
        console.print("Unknown command: ").print(line).print("  (type 'help')\n");
        console.set_color(kText);
    }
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
    if (key == keyboard::KeyUp) { replace_line(g_prev); return; }
    if (key > 0xFF) return; // інші стрілки поки ігноруємо

    const char c = static_cast<char>(key);
    console.show_cursor(false);

    if (c == '\n') {
        console.print('\n');
        g_line[g_len] = '\0';
        if (g_len) {
            for (unsigned i = 0; i <= g_len; ++i) g_prev[i] = g_line[i];
        }
        execute(g_line);
        g_len = 0;
        prompt();
        return;
    }
    if (c == '\b') {
        if (g_len) { --g_len; console.backspace(); }
    } else if (c >= ' ' && c <= '~' && g_len < kMaxLine) {
        g_line[g_len++] = c;
        console.print(c);
    }
    console.show_cursor(true);
}

} // namespace shell
