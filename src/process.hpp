// Програми (процеси): завантаження ELF з файлу, власний адресний простір,
// запуск у кільці 3 і прибирання після завершення або падіння.
#pragma once
#include <stdint.h>
#include "vfs.hpp"
#include "scheduler.hpp"
#include "perms.hpp"

namespace proc {

constexpr int kMaxFds = 16;
constexpr uint64_t kUserStackTop = 0x00007FFFFFFFF000ull;
constexpr uint64_t kUserStackSize = 256 * 1024;

struct OpenFile {
    bool used;
    bool writable;
    char path[vfs::kMaxPath];
    uint64_t offset;
};

struct Process {
    char name[24];
    char cwd[vfs::kMaxPath];
    char args[256];               // командний рядок: "hello world 42"
    uint64_t space;               // CR3 програми
    uint64_t entry;
    uint64_t brk_start, brk;      // купа програми (росте через SYS_SBRK)
    int exit_code;
    volatile bool finished;       // програма завершилась і пам'ять звільнено
    sched::Thread* thread;
    OpenFile files[kMaxFds];
    void* window;                 // вікно програми (userwin), якщо вона його відкрила
    uint32_t sockets;             // з'єднання TCP програми (біт на номер) — закрити при виході
    perms::Set perms;             // що програмі дозволено (пісочниця)
    char out_path[vfs::kMaxPath]; // не порожній — stdout і stderr ідуть у цей файл (SYS_RUN)
    uint64_t out_off;
};

// Завантажити ELF і запустити. error — опис помилки, якщо повернуто nullptr.
Process* spawn(const char* path, const char* args, const char* cwd, const char*& error);

Process* current();               // процес поточного потоку (або nullptr)

} // namespace proc
