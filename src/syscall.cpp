#include "net.hpp"
#include "lock.hpp"
#include "hda.hpp"
#include "wifi.hpp"
#include "capture.hpp"
#include "syscall.hpp"
#include "smp.hpp"
#include "process.hpp"
#include "userwin.hpp"
#include "shell.hpp"
#include "gui.hpp"
#include "apps.hpp"
#include "console.hpp"
#include "keyboard.hpp"
#include "scheduler.hpp"
#include "timer.hpp"
#include "rtc.hpp"
#include "vfs.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "../abi/syscalls.h"

extern "C" void* memset(void*, int, size_t);

namespace syscall {

namespace {

constexpr int64_t E_FAIL = -1, E_BADPTR = -2, E_BADFD = -3, E_NOENT = -4, E_NOSPACE = -5;   // E_DENIED (-6) — з abi/syscalls.h
constexpr uint64_t kUserLimit = 0x0000800000000000ull;

// Вказівник з програми мусить лежати в її половині адресного простору.
bool user_range(uint64_t ptr, uint64_t len) {
    return ptr != 0 && ptr < kUserLimit && len <= kUserLimit - ptr;
}

// Скопіювати рядок шляху з програми і перетворити на абсолютний.
bool user_path(proc::Process* p, uint64_t ptr, char out[vfs::kMaxPath]) {
    if (!user_range(ptr, 1)) return false;
    char tmp[vfs::kMaxPath];
    const char* s = reinterpret_cast<const char*>(ptr);
    int i = 0;
    for (; i < vfs::kMaxPath - 1; ++i) {
        if (!user_range(ptr + uint64_t(i), 1)) return false;
        tmp[i] = s[i];
        if (!tmp[i]) break;
    }
    tmp[i] = '\0';
    vfs::resolve(p->cwd, tmp, out);
    return true;
}

int64_t sys_write(proc::Process* p, uint64_t fd, uint64_t buf, uint64_t len) {
    if (!user_range(buf, len)) return E_BADPTR;
    const char* data = reinterpret_cast<const char*>(buf);
    if ((fd == STDOUT || fd == STDERR) && p->out_path[0]) {     // вивід у файл (SYS_RUN)
        const int64_t n = vfs::write(p->out_path, p->out_off, data, len);
        if (n > 0) p->out_off += uint64_t(n);
        return int64_t(len);
    }
    if (fd == STDOUT || fd == STDERR) {
        if (fd == STDERR) console.set_color({255, 140, 120});
        for (uint64_t i = 0; i < len; ++i) {
            const char c = data[i];
            if (c == '\b') console.backspace();
            // Байти 0x80+ — UTF-8 (консоль складає їх у літери кирилиці тощо).
            else console.print((c == '\n' || c == '\r' || c == '\t' || (c >= ' ' && c <= '~') || (c & 0x80)) ? c : '?');
        }
        if (fd == STDERR) console.set_color({220, 220, 220});
        return int64_t(len);
    }
    if (fd >= uint64_t(proc::kMaxFds) || !p->files[fd].used) return E_BADFD;
    proc::OpenFile& f = p->files[fd];
    if (!f.writable) return E_BADFD;
    const int64_t n = vfs::write(f.path, f.offset, data, len);
    if (n < 0) return E_NOSPACE;
    f.offset += uint64_t(n);
    return n;
}

int64_t sys_read(proc::Process* p, uint64_t fd, uint64_t buf, uint64_t len) {
    if (!user_range(buf, len)) return E_BADPTR;
    char* out = reinterpret_cast<char*>(buf);
    if (fd == STDIN) {
        // Чекаємо хоча б одну клавішу, потім віддаємо все, що вже набралось.
        int key;
        for (;;) {   // клавіші — терміналу, лише якщо у фокусі не вікно програми
            // Клавіші — лише коли у фокусі термінал, з якого запущено програму.
            if (gui::desktop.focused() && gui::desktop.focused() == sched::current()->terminal &&
                (key = keyboard::get_char()) >= 0) break;
            sched::sleep_ms(10);
        }
        uint64_t n = 0;
        do {
            if (key < 0x100) out[n++] = char(key);       // стрілки програмам поки не передаємо
            else if (key >= 0x400) {                     // кирилиця — байтами UTF-8
                char u[4];
                const int k = keyboard::utf8_encode(key, u);
                if (n + uint64_t(k) > len) break;
                for (int i = 0; i < k; ++i) out[n++] = u[i];
            }
        } while (n < len && (key = keyboard::get_char()) >= 0);
        return int64_t(n);
    }
    if (fd >= uint64_t(proc::kMaxFds) || !p->files[fd].used) return E_BADFD;
    proc::OpenFile& f = p->files[fd];
    const int64_t n = vfs::read(f.path, f.offset, out, len);
    if (n < 0) return E_FAIL;
    f.offset += uint64_t(n);
    return n;
}

int64_t sys_open(proc::Process* p, uint64_t path_ptr, uint64_t mode) {
    char path[vfs::kMaxPath];
    if (!user_path(p, path_ptr, path)) return E_BADPTR;
    if (!perms::need_path(p->perms, path, mode != OPEN_READ)) return E_DENIED;   // пісочниця
    int fd = 3;                                       // 0, 1, 2 — стандартні потоки
    while (fd < proc::kMaxFds && p->files[fd].used) ++fd;
    if (fd == proc::kMaxFds) return E_FAIL;

    vfs::Entry e;
    uint64_t offset = 0;
    if (mode == OPEN_READ) {
        if (!vfs::stat(path, e) || e.is_dir) return E_NOENT;
    } else {
        if (!vfs::writable(path) || !vfs::create(path)) return E_FAIL;
        if (mode == OPEN_WRITE) vfs::truncate(path);
        else if (vfs::stat(path, e)) offset = e.size;  // OPEN_APPEND
    }
    proc::OpenFile& f = p->files[fd];
    f.used = true;
    f.writable = mode != OPEN_READ;
    f.offset = offset;
    for (int i = 0; i < vfs::kMaxPath; ++i) f.path[i] = path[i];
    return fd;
}

// Завдання SYS_RUN: програма, яку запустила інша і чекає на її завершення.
struct Job { proc::Process* p; uint64_t owner; };
Job g_jobs[16];

int64_t sys_run(proc::Process* p, uint64_t path_ptr, uint64_t args_ptr, uint64_t out_ptr) {
    char path[vfs::kMaxPath], out[vfs::kMaxPath], args[256];
    if (!user_path(p, path_ptr, path) || !user_path(p, out_ptr, out)) return E_BADPTR;
    if (!perms::need_cap(p->perms, perms::Spawn)) return E_DENIED;
    if (!perms::need_path(p->perms, out, true)) return E_DENIED;
    int n = 0;
    if (args_ptr && user_range(args_ptr, 1)) {
        const char* s = reinterpret_cast<const char*>(args_ptr);
        for (; n < 255 && user_range(args_ptr + uint64_t(n), 1) && s[n]; ++n) args[n] = s[n];
    } else {
        for (; n < 255 && path[n]; ++n) args[n] = path[n];
    }
    args[n] = 0;
    int slot = -1;
    for (int i = 0; i < 16; ++i) if (!g_jobs[i].p) { slot = i; break; }
    if (slot < 0) return E_FAIL;
    if (!vfs::writable(out) || !vfs::create(out)) return E_FAIL;
    vfs::truncate(out);
    const char* error = nullptr;
    proc::Process* c = proc::spawn(path, args, p->cwd, error);
    if (!c) return E_NOENT;
    {
        IrqGuard guard;
        for (int i = 0; i < vfs::kMaxPath; ++i) c->out_path[i] = out[i];
        c->out_off = 0;
        c->thread->con = nullptr;
        c->thread->terminal = nullptr;
    }
    g_jobs[slot] = {c, uint64_t(p->thread->id)};
    return slot;
}

int64_t sys_run_wait(proc::Process* p, uint64_t job, uint64_t timeout_ms) {
    if (job >= 16 || !g_jobs[job].p || g_jobs[job].owner != uint64_t(p->thread->id)) return E_BADFD;
    proc::Process* c = g_jobs[job].p;
    const uint64_t until = timer::ticks() + (timeout_ms * timer::kHz + 999) / 1000;
    while (!c->finished) {
        if (timer::ticks() >= until) return RUN_STILL;
        sched::sleep_ms(10);
    }
    const int code = c->exit_code;
    g_jobs[job].p = nullptr;
    delete c;
    return code;
}

int64_t sys_sbrk(proc::Process* p, int64_t inc) {
    const uint64_t old = p->brk;
    if (inc < 0) return E_FAIL;                        // зменшення поки не підтримуємо
    const uint64_t want = p->brk + uint64_t(inc);
    if (want > proc::kUserStackTop - proc::kUserStackSize - 0x100000) return E_FAIL;  // не наїхати на стек
    for (uint64_t v = (p->brk + 0xFFF) & ~0xFFFull; v < want; v += 0x1000) {
        const uint64_t phys = pmm::alloc_page();
        if (!phys) return E_FAIL;
        memset(pmm::phys_to_virt<void>(phys), 0, 0x1000);
        if (!vmm::map_user(p->space, v, phys, vmm::Writable | vmm::NoExecute)) return E_FAIL;
    }
    p->brk = want;
    return int64_t(old);
}

struct ListCtx { char* out; uint64_t cap, used; };

int64_t sys_listdir(proc::Process* p, uint64_t path_ptr, uint64_t buf, uint64_t len) {
    char path[vfs::kMaxPath];
    if (!user_path(p, path_ptr, path)) return E_BADPTR;
    if (!user_range(buf, len)) return E_BADPTR;
    if (!perms::may_list(p->perms, path)) return E_DENIED;
    ListCtx ctx{reinterpret_cast<char*>(buf), len, 0};
    const bool ok = vfs::list(path, [](const vfs::Entry& e, void* c) {
        auto* x = static_cast<ListCtx*>(c);
        for (int i = 0; e.name[i] && x->used + 2 < x->cap; ++i) x->out[x->used++] = e.name[i];
        if (e.is_dir && x->used + 2 < x->cap) x->out[x->used++] = '/';
        if (x->used + 1 < x->cap) x->out[x->used++] = '\n';
    }, &ctx);
    if (!ok) return E_NOENT;
    if (ctx.used < len) ctx.out[ctx.used] = '\0';
    return int64_t(ctx.used);
}

} // namespace

void dispatch_body(InterruptFrame* f);

// Системний виклик: код ядра — лише на першому ядрі. Програма з другого ядра переходить
// на перше на час виклику, а після нього знову може працювати будь-де.
void dispatch(InterruptFrame* f) {
    // Прості виклики, що лише читають лічильники, — прямо тут, на будь-якому ядрі.
    if (f->rax == SYS_UPTIME) { f->rax = timer::ticks() * 1000 / timer::kHz; return; }
    if (f->rax == SYS_GETPID) { f->rax = sched::current()->id; return; }
    if (f->rax == SYS_TZ) { f->rax = uint64_t(int64_t(rtc::zone_offset_min() + (rtc::zone_dst() && rtc::dst_active() ? 60 : 0))); return; }
    if (f->rax == SYS_TIME && smp::cpu() != 0) {
        if (const uint32_t t = rtc::recent_unix_time()) { f->rax = t; return; }
    }
    sched::to_first_core();
    dispatch_body(f);
    asm volatile("cli");
    if (sched::Thread* t = sched::current()) t->in_user = true;
}

void dispatch_body(InterruptFrame* f) {
    proc::Process* p = proc::current();
    if (!p) { f->rax = uint64_t(E_FAIL); return; }
    asm volatile("sti");   // системний виклик може бути довгим — таймер має працювати

    const uint64_t a = f->rdi, b = f->rsi, c = f->rdx;
    int64_t r = E_FAIL;
    switch (f->rax) {
        case SYS_EXIT:
            p->exit_code = int(a);
            sched::exit();
        case SYS_WRITE:  r = sys_write(p, a, b, c); break;
        case SYS_READ:   r = sys_read(p, a, b, c); break;
        case SYS_OPEN:   r = sys_open(p, a, b); break;
        case SYS_CLOSE:
            if (a >= 3 && a < uint64_t(proc::kMaxFds) && p->files[a].used) { p->files[a].used = false; r = 0; }
            else r = E_BADFD;
            break;
        case SYS_SBRK:   r = sys_sbrk(p, int64_t(a)); break;
        case SYS_TIME:   r = rtc::unix_time(); break;
        case SYS_SLEEP:  sched::sleep_ms(a); r = 0; break;
        case SYS_UPTIME: r = int64_t(timer::ticks() * 1000 / timer::kHz); break;
        case SYS_GETPID: r = sched::current()->id; break;
        case SYS_LISTDIR: r = sys_listdir(p, a, b, c); break;
        case SYS_MKDIR: {
            char path[vfs::kMaxPath];
            if (!user_path(p, a, path)) r = E_BADPTR;
            else if (!perms::need_path(p->perms, path, true)) r = E_DENIED;
            else r = vfs::mkdir(path) ? 0 : E_FAIL;
            break;
        }
        case SYS_REMOVE: {
            char path[vfs::kMaxPath];
            if (!user_path(p, a, path)) r = E_BADPTR;
            else if (!perms::need_path(p->perms, path, true)) r = E_DENIED;
            else r = vfs::remove(path) ? 0 : E_FAIL;
            break;
        }
        case SYS_STAT: {
            char path[vfs::kMaxPath];
            vfs::Entry e;
            if (!user_path(p, a, path) || !user_range(b, 16)) { r = E_BADPTR; break; }
            if (!perms::can_see(p->perms, path)) { r = E_NOENT; break; }   // без запиту: лише видимі теки
            if (!vfs::stat(path, e)) { r = E_NOENT; break; }
            auto* out = reinterpret_cast<uint64_t*>(b);
            out[0] = e.size;
            out[1] = e.is_dir ? 1 : 0;
            r = 0;
            break;
        }
        case SYS_STAT2: {
            char path[vfs::kMaxPath];
            vfs::Entry e;
            if (!user_path(p, a, path) || !user_range(b, 32)) { r = E_BADPTR; break; }
            if (!perms::can_see(p->perms, path)) { r = E_NOENT; break; }
            if (!vfs::stat(path, e)) { r = E_NOENT; break; }
            auto* out = reinterpret_cast<uint64_t*>(b);
            out[0] = e.size; out[1] = e.is_dir ? 1 : 0; out[2] = e.mtime; out[3] = e.btime;
            r = 0;
            break;
        }
        case SYS_RENAME: {
            char from[vfs::kMaxPath], to[vfs::kMaxPath];
            if (!user_path(p, a, from) || !user_path(p, b, to)) r = E_BADPTR;
            else if (!perms::need_path(p->perms, from, true) || !perms::need_path(p->perms, to, true)) r = E_DENIED;
            else r = vfs::rename(from, to) ? 0 : E_FAIL;
            break;
        }
        case SYS_SPAWN: {
            char path[vfs::kMaxPath], args[256];
            if (!user_path(p, a, path)) { r = E_BADPTR; break; }
            if (!perms::need_cap(p->perms, perms::Spawn)) { r = E_DENIED; break; }
            // Аргументи: копіюємо обережно (до 255 символів), за замовчуванням — сам шлях.
            int n = 0;
            if (b && user_range(b, 1)) {
                const char* s = reinterpret_cast<const char*>(b);
                for (; n < 255 && user_range(b + uint64_t(n), 1) && s[n]; ++n) args[n] = s[n];
            } else {
                for (; n < 255 && path[n]; ++n) args[n] = path[n];
            }
            args[n] = 0;
            r = shell::spawn_detached(path, args, p->cwd) ? 0 : E_FAIL;
            break;
        }
        case SYS_WIN_CREATE:  r = userwin::create(p, a, b, c); break;
        case SYS_WIN_PRESENT: r = userwin::present(p, a, b, c, f->r10, f->r8); break;
        case SYS_WIN_EVENT:   r = userwin::next_event(p, a, int64_t(b)); break;
        case SYS_WIN_CLOSE:   userwin::destroy(p); r = 0; break;
        case SYS_WIN_RESIZABLE: r = userwin::set_resizable(p, a, b); break;
        case SYS_WIFI_NETWORK: {
            if (!user_range(b, sizeof(zwifi_net))) { r = E_BADPTR; break; }
            if (!perms::need_cap(p->perms, perms::Wifi)) { r = E_DENIED; break; }
            static wifi::Network nets[32];
            const int n = wifi::networks(nets, 32);
            if (int64_t(a) < 0 || int64_t(a) >= n) { r = E_FAIL; break; }
            auto* out = reinterpret_cast<zwifi_net*>(b);
            for (int i = 0; i < 33; ++i) out->ssid[i] = nets[a].ssid[i];
            out->rssi = nets[a].rssi;
            out->secured = nets[a].secured ? 1 : 0;
            out->saved = wifi::is_saved(nets[a].ssid) ? 1 : 0;
            r = 0;
            break;
        }
        case SYS_NET_RESOLVE: {
            char name[128];
            if (!user_range(a, 1) || !user_range(b, 4)) { r = E_BADPTR; break; }
            {
                const char* src = reinterpret_cast<const char*>(a);
                int n = 0;
                for (; n < 127 && user_range(a + uint64_t(n), 1) && src[n]; ++n) name[n] = src[n];
                name[n] = 0;
            }
            if (!perms::need_cap(p->perms, perms::Net)) { r = E_DENIED; break; }
            uint32_t ip;
            net::ResolveError why;
            if (!net::resolve(name, ip, &why)) {
                r = why == net::ResolveError::Offline ? NET_E_OFFLINE : why == net::ResolveError::NoName ? NET_E_NONAME : NET_E_NOREPLY;
                break;
            }
            auto* out = reinterpret_cast<uint8_t*>(b);
            for (int i = 0; i < 4; ++i) out[i] = uint8_t(ip >> (8 * i));
            r = 0;
            break;
        }
        case SYS_TCP_CONNECT: {
            if (!user_range(a, 4)) { r = E_BADPTR; break; }
            if (!perms::need_cap(p->perms, perms::Net)) { r = E_DENIED; break; }
            const auto* ipb = reinterpret_cast<const uint8_t*>(a);
            const uint32_t ip = ipb[0] | (ipb[1] << 8) | (ipb[2] << 16) | (uint32_t(ipb[3]) << 24);
            uint32_t timeout = uint32_t(c) ? uint32_t(c) : 10000;
            if (timeout > 60000) timeout = 60000;
            const int s = net::tcp_connect(ip, uint16_t(b), timeout);
            if (s < 0) { r = E_FAIL; break; }
            p->sockets |= 1u << s;
            r = s;
            break;
        }
        case SYS_TCP_SEND: {
            if (a >= 32 || !(p->sockets & (1u << a))) { r = E_FAIL; break; }
            if (!user_range(b, c)) { r = E_BADPTR; break; }
            r = net::tcp_send(int(a), reinterpret_cast<const void*>(b), c);
            break;
        }
        case SYS_TCP_RECV: {
            if (a >= 32 || !(p->sockets & (1u << a))) { r = E_FAIL; break; }
            if (!user_range(b, c)) { r = E_BADPTR; break; }
            int64_t timeout = int64_t(f->r10);
            if (timeout < 0 || timeout > 60000) timeout = 60000;
            r = net::tcp_recv_ex(int(a), reinterpret_cast<void*>(b), c, uint32_t(timeout));
            break;
        }
        case SYS_TCP_CLOSE: {
            if (a < 32 && (p->sockets & (1u << a))) { net::tcp_close(int(a)); p->sockets &= ~(1u << a); }
            r = 0;
            break;
        }
        case SYS_SCREEN_GRAB: {
            const int64_t x = int64_t(b), y = int64_t(c), w = int64_t(f->r10), h = int64_t(f->r8 & 0xFFFFF);
            if (w <= 0 || h <= 0 || w > 4096 || h > 4096 || !user_range(a, uint64_t(w * h * 4))) { r = E_BADPTR; break; }
            if (!perms::need_cap(p->perms, perms::Screen)) { r = E_DENIED; break; }
            const int64_t g = capture::grab(reinterpret_cast<uint32_t*>(a), x, y, w, h, (f->r8 >> 20) & 1);
            r = g < 0 ? uint64_t(E_DENIED) : uint64_t(g);
            break;
        }
        case SYS_EJECT: {                               // безпечно вийняти носій
            char name[24]; int n = 0;
            if (!a || !user_range(a, 1)) { r = E_BADPTR; break; }
            { const char* s = reinterpret_cast<const char*>(a); for (; n < 23 && user_range(a + uint64_t(n), 1) && s[n]; ++n) name[n] = s[n]; }
            name[n] = 0;
            r = apps::storage_eject(name) ? 0 : E_NOENT;
            break;
        }
        case SYS_DISK_SPACE: {                          // розмір носія для Files ("SD card 128 GB")
            char name[24]; int n = 0;
            if (!user_range(b, 24)) { r = E_BADPTR; break; }
            if (!a || !user_range(a, 1)) { r = E_BADPTR; break; }
            { const char* s = reinterpret_cast<const char*>(a); for (; n < 23 && user_range(a + uint64_t(n), 1) && s[n]; ++n) name[n] = s[n]; }
            name[n] = 0;
            r = E_NOENT;
            for (int i = 0; i < vfs::mount_count(); ++i) {
                const char* m = vfs::mount_name(i);
                int k = 0;
                while (m[k] && m[k] == name[k]) ++k;
                if (m[k] || name[k]) continue;
                uint64_t total = 0, free = 0;
                if (!vfs::mount_fs(i)->space(total, free)) total = free = 0;
                char root[28] = "/";
                for (int j = 0; name[j] && j < 26; ++j) { root[j + 1] = name[j]; root[j + 2] = 0; }
                auto* out = reinterpret_cast<uint64_t*>(b);
                out[0] = total; out[1] = free; out[2] = vfs::writable(root) ? 1 : 0;
                r = 0;
                break;
            }
            break;
        }
        case SYS_REC_DONE: {
            if (!perms::need_cap(p->perms, perms::Screen)) { r = E_DENIED; break; }
            char msg[64]; int n = 0;
            if (b && user_range(b, 1)) { const char* s = reinterpret_cast<const char*>(b); for (; n < 63 && user_range(b + uint64_t(n), 1) && s[n]; ++n) msg[n] = s[n]; }
            msg[n] = 0;
            capture::rec_finished(a != 0, msg);
            r = 0;
            break;
        }
        case SYS_WIFI_SAVED: {
            if (!user_range(b, 33)) { r = E_BADPTR; break; }
            if (!perms::need_cap(p->perms, perms::Wifi)) { r = E_DENIED; break; }
            char ssid[33]; bool autoc;
            if (!wifi::saved_info(int(a), ssid, autoc)) { r = E_FAIL; break; }
            for (int i = 0; i < 33; ++i) reinterpret_cast<char*>(b)[i] = ssid[i];
            r = 0;
            break;
        }
        case SYS_WIFI_SAVE: {
            if (!perms::need_cap(p->perms, perms::Wifi)) { r = E_DENIED; break; }
            char ssid[33], pass[64];
            int n = 0, m = 0;
            if (a && user_range(a, 1)) { const char* s = reinterpret_cast<const char*>(a); for (; n < 32 && user_range(a + uint64_t(n), 1) && s[n]; ++n) ssid[n] = s[n]; }
            if (b && user_range(b, 1)) { const char* s = reinterpret_cast<const char*>(b); for (; m < 63 && user_range(b + uint64_t(m), 1) && s[m]; ++m) pass[m] = s[m]; }
            ssid[n] = 0; pass[m] = 0;
            r = wifi::save_password(ssid, pass) ? 0 : E_FAIL;
            for (int i = 0; i < 64; ++i) pass[i] = 0;
            break;
        }
        case SYS_WIFI_CONNECT: {
            if (!perms::need_cap(p->perms, perms::Wifi)) { r = E_DENIED; break; }
            char pass[64];
            int n = 0;
            if (b && user_range(b, 1)) {
                const char* s = reinterpret_cast<const char*>(b);
                for (; n < 63 && user_range(b + uint64_t(n), 1) && s[n]; ++n) pass[n] = s[n];
            }
            pass[n] = 0;
            r = wifi::connect(int(a), pass) ? 0 : E_FAIL;
            for (int i = 0; i < 64; ++i) pass[i] = 0;        // пароль у пам'яті ядра не лишаємо
            break;
        }
        case SYS_SEEK: {                                  // whence: 0 — від початку, 1 — від поточного, 2 — від кінця
            if (a < 3 || a >= uint64_t(proc::kMaxFds) || !p->files[a].used) { r = E_BADFD; break; }
            proc::OpenFile& of = p->files[a];
            int64_t base = 0;
            if (c == 1) base = int64_t(of.offset);
            else if (c == 2) { vfs::Entry e; if (!vfs::stat(of.path, e)) { r = E_FAIL; break; } base = int64_t(e.size); }
            else if (c != 0) { r = E_FAIL; break; }
            const int64_t pos = base + int64_t(b);
            if (pos < 0) { r = E_FAIL; break; }
            of.offset = uint64_t(pos);
            r = pos;
            break;
        }
        case SYS_RUN:      r = sys_run(p, a, b, c); break;
        case SYS_AUDIO_WRITE:
            if (!user_range(a, b)) { r = E_BADPTR; break; }
            r = hda::write(reinterpret_cast<const void*>(a), b, p->thread->id);
            if (r == -1) r = E_FAIL;
            break;
        case SYS_AUDIO_READ:
            if (!a) { hda::stop_recording(p->thread->id); r = 0; break; }
            if (!user_range(a, b)) { r = E_BADPTR; break; }
            if (!hda::can_record()) { r = E_FAIL; break; }
            if (!perms::need_cap(p->perms, perms::Mic)) { r = E_DENIED; break; }
            r = hda::read(reinterpret_cast<void*>(a), b, p->thread->id, c != 1);   // c == 1 — не чекати
            if (r == -1) r = E_FAIL;
            break;
        case SYS_AUDIO_VOLUME:
            if (int64_t(a) >= 0) hda::set_volume(int(a));
            r = hda::volume();
            break;
        case SYS_RUN_WAIT: r = sys_run_wait(p, a, b); break;
        case SYS_GETCWD: {
            uint64_t n = 0;
            while (n < uint64_t(vfs::kMaxPath) && p->cwd[n]) ++n;
            if (!user_range(a, n + 1) || b < n + 1) { r = E_BADPTR; break; }
            char* out = reinterpret_cast<char*>(a);
            for (uint64_t i = 0; i <= n; ++i) out[i] = p->cwd[i];
            r = int64_t(n);
            break;
        }
        default: break;
    }
    asm volatile("cli");
    f->rax = uint64_t(r);
}

} // namespace syscall
