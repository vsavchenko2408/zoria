// Командна оболонка ядра: читає рядок з клавіатури і виконує команди.
#pragma once

class Console;

namespace shell {

// Оболонок може бути кілька — по одній на вікно терміналу.
void open(Console* con, void* window);   // нова оболонка, що друкує в con і слухає клавіші window
void close(void* window);                // закрили вікно: зупинити оболонку і її програму
void on_key(int key);                    // обробити одну клавішу (у потоці оболонки)

bool launch(const char* name);           // запустити програму з /initrd/bin без терміналу (меню)
bool spawn_detached(const char* path, const char* args, const char* cwd);   // те саме за шляхом
void reap_orphans();                     // прибрати завершені програми без терміналу
[[noreturn]] void reboot();
void boot_update_thread(void*);          // пункт меню "update from USB stick": поставити цю версію на диск

} // namespace shell
