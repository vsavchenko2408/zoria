#include "net.hpp"
#include "process.hpp"
#include "userwin.hpp"
#include "pmm.hpp"
#include "vmm.hpp"
#include "lock.hpp"

extern "C" void* memcpy(void*, const void*, size_t);
extern "C" void* memset(void*, int, size_t);
extern "C" [[noreturn]] void enter_user(uint64_t rip, uint64_t rsp, uint64_t argc, uint64_t argv);

namespace proc {

namespace {

// ---- Формат ELF64 (той самий, що видає GCC/ld) ----
struct Elf64Header {
    uint8_t ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct Elf64Phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};
constexpr uint32_t PT_LOAD = 1;
constexpr uint32_t PF_X = 1, PF_W = 2;
constexpr uint16_t ET_EXEC = 2, EM_X86_64 = 62;

constexpr uint64_t kPage = pmm::kPageSize;

void copy_str(char* dst, const char* src, int max) {
    int i = 0;
    for (; src[i] && i < max - 1; ++i) dst[i] = src[i];
    dst[i] = '\0';
}

// Перший запуск потоку програми: уже в її адресному просторі (CR3 перемкнув планувальник).
void process_main(void* arg) {
    auto* p = static_cast<Process*>(arg);

    // argv кладемо на верх стеку програми: спершу рядки, потім масив вказівників.
    char* strings = reinterpret_cast<char*>(kUserStackTop - 512);
    copy_str(strings, p->args, 256);
    uint64_t* argv = reinterpret_cast<uint64_t*>(kUserStackTop - 1024);
    int argc = 0;
    for (char* s = strings; *s && argc < 31;) {
        while (*s == ' ') *s++ = '\0';
        if (!*s) break;
        argv[argc++] = reinterpret_cast<uint64_t>(s);
        while (*s && *s != ' ') ++s;
    }
    argv[argc] = 0;

    const uint64_t rsp = (kUserStackTop - 1024 - 64) & ~0xFull; // вирівнювання 16 для _start
    asm volatile("cli");
    sched::current()->in_user = true;              // далі — код програми: можна й на другому ядрі
    enter_user(p->entry, rsp, uint64_t(argc), reinterpret_cast<uint64_t>(argv));
}

void process_reaped(sched::Thread* t) {
    auto* p = static_cast<Process*>(t->process);
    if (!p) return;
    userwin::destroy(p);                     // вікно програми зникає разом з нею
    for (int i = 0; i < 32; ++i) if (p->sockets & (1u << i)) net::tcp_close(i);
    p->sockets = 0;
    vmm::destroy_address_space(p->space);   // усі сторінки програми — назад у PMM
    p->space = 0;
    p->finished = true;
}

void process_crashed() {
    if (Process* p = current()) p->exit_code = -1;
}

bool map_zeroed(uint64_t space, uint64_t virt, uint64_t flags, uint8_t*& page) {
    const uint64_t phys = pmm::alloc_page();
    if (!phys) return false;
    page = pmm::phys_to_virt<uint8_t>(phys);
    memset(page, 0, kPage);
    return vmm::map_user(space, virt, phys, flags);
}

} // namespace

Process* current() {
    sched::Thread* t = sched::current();
    return t ? static_cast<Process*>(t->process) : nullptr;
}

Process* spawn(const char* path, const char* args, const char* cwd, const char*& error) {
    vfs::Entry e;
    if (!vfs::stat(path, e) || e.is_dir) { error = "file not found"; return nullptr; }
    if (e.size < sizeof(Elf64Header) || e.size > 64 * 1024 * 1024) { error = "not a program (bad size)"; return nullptr; }

    auto* file = new uint8_t[e.size];
    if (vfs::read(path, 0, file, e.size) != int64_t(e.size)) { delete[] file; error = "read error"; return nullptr; }

    const auto* h = reinterpret_cast<const Elf64Header*>(file);
    const bool valid = h->ident[0] == 0x7F && h->ident[1] == 'E' && h->ident[2] == 'L' && h->ident[3] == 'F'
                    && h->ident[4] == 2 /* 64-біт */ && h->ident[5] == 1 /* little-endian */
                    && h->type == ET_EXEC && h->machine == EM_X86_64
                    && h->phentsize == sizeof(Elf64Phdr) && h->phoff + uint64_t(h->phnum) * sizeof(Elf64Phdr) <= e.size;
    if (!valid) { delete[] file; error = "not a Zoria program (expected ELF64 x86-64 executable)"; return nullptr; }

    const uint64_t space = vmm::create_address_space();
    if (!space) { delete[] file; error = "out of memory"; return nullptr; }

    auto fail = [&](const char* why) -> Process* {
        vmm::destroy_address_space(space);
        delete[] file;
        error = why;
        return nullptr;
    };

    // Сегменти PT_LOAD: кожну сторінку — виділити, обнулити, скопіювати частину файлу.
    uint64_t top = 0;
    const auto* ph = reinterpret_cast<const Elf64Phdr*>(file + h->phoff);
    for (int i = 0; i < h->phnum; ++i) {
        const Elf64Phdr& s = ph[i];
        if (s.type != PT_LOAD || s.memsz == 0) continue;
        if (s.vaddr + s.memsz >= 0x0000700000000000ull || s.vaddr < 0x10000 || s.filesz > s.memsz
            || s.offset + s.filesz > e.size) return fail("bad ELF segment");
        uint64_t flags = 0;
        if (s.flags & PF_W) flags |= vmm::Writable;
        if (!(s.flags & PF_X)) flags |= vmm::NoExecute;   // дані виконувати не можна

        for (uint64_t page = s.vaddr & ~(kPage - 1); page < s.vaddr + s.memsz; page += kPage) {
            uint8_t* mem;
            // Сторінка може належати двом сегментам (zcc кладе їх щільно): права — об'єднання прав усіх.
            uint64_t pflags = flags;
            for (int j = 0; j < h->phnum; ++j) {
                const Elf64Phdr& o = ph[j];
                if (o.type != PT_LOAD || !o.memsz || o.vaddr >= page + kPage || o.vaddr + o.memsz <= page) continue;
                if (o.flags & PF_W) pflags |= vmm::Writable;
                if (o.flags & PF_X) pflags &= ~vmm::NoExecute;
            }
            const uint64_t existing = vmm::translate_in(space, page);
            if (existing) {
                mem = pmm::phys_to_virt<uint8_t>(existing & ~(kPage - 1)); // сторінку вже спільно використовує інший сегмент
                vmm::map_user(space, page, existing & ~(kPage - 1), pflags);
            } else if (!map_zeroed(space, page, pflags, mem)) {
                return fail("out of memory");
            }
            // Яка частина файлу потрапляє на цю сторінку.
            const uint64_t from = page > s.vaddr ? page : s.vaddr;
            const uint64_t to_file = s.vaddr + s.filesz;
            const uint64_t to = page + kPage < to_file ? page + kPage : to_file;
            if (to > from) memcpy(mem + (from - page), file + s.offset + (from - s.vaddr), to - from);
        }
        if (s.vaddr + s.memsz > top) top = s.vaddr + s.memsz;
    }
    if (!top) return fail("ELF has no loadable segments");
    const uint64_t entry = h->entry;   // h вказує всередину file — прочитати ДО delete[] file!

    // Стек програми.
    for (uint64_t v = kUserStackTop - kUserStackSize; v < kUserStackTop; v += kPage) {
        uint8_t* mem;
        if (!map_zeroed(space, v, vmm::Writable | vmm::NoExecute, mem)) return fail("out of memory");
    }
    auto* ps = new perms::Set;                   // права — за таблицею й збереженими дозволами (за відбитком файлу)
    perms::for_program(path, file, e.size, *ps);
    delete[] file;

    auto* p = new Process{};
    const char* name = path;
    for (const char* c = path; *c; ++c) if (*c == '/') name = c + 1;
    copy_str(p->name, name, sizeof(p->name));
    copy_str(p->cwd, cwd, vfs::kMaxPath);
    copy_str(p->args, args, sizeof(p->args));
    p->perms = *ps;
    delete ps;
    p->space = space;
    p->entry = entry;
    p->brk_start = p->brk = (top + kPage - 1) & ~(kPage - 1);

    // Потік програми: CR3 — її простір; критичним не є (падіння вбиває лише його).
    // Під захистом: поля мають бути заповнені до того, як потік уперше запуститься.
    IrqGuard guard;
    p->thread = sched::spawn(p->name, process_main, p, false, space);
    if (!p->thread) { vmm::destroy_address_space(space); delete p; error = "too many threads"; return nullptr; }
    p->thread->process = p;
    p->thread->on_reap = process_reaped;
    p->thread->on_crash = process_crashed;
    return p;
}

} // namespace proc
