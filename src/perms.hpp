// Дозволи програм (пісочниця). Кожна програма отримує лише те, що їй дозволено:
//  * мережа, Wi-Fi, запуск інших програм — окремі права;
//  * файли — лише в дозволених теках (читати або змінювати).
// Вбудовані програми (/initrd/bin) беруть права з /initrd/etc/permissions (файл лише для читання).
// Коли програма хоче більше — Zoria питає користувача у вікні, яке малює ядро:
// "Allow once" / "Always allow" / "Deny". "Always" зберігається в <config>/permissions разом
// з відбитком SHA-256 файлу програми: якщо файл підмінять, дозвіл до нього не перейде.
// Тека налаштувань Zoria (/hdXpY/zoria — там і ключ Wi-Fi) програмам недоступна ніколи.
#pragma once
#include <stdint.h>

namespace perms {

enum Cap : uint32_t { Net = 1, Wifi = 2, Spawn = 4, Mic = 8, Screen = 16 };

constexpr int kMaxRules = 16;
struct Rule { char prefix[72]; uint8_t write; uint8_t deny; };

struct Set {
    uint32_t caps = 0;            // дозволено
    uint32_t denied = 0;          // користувач відмовив (до кінця роботи програми)
    Rule rules[kMaxRules];
    int nrules = 0;
    bool system = false;          // вбудована програма з /initrd/bin
    char hash[65] = {};           // SHA-256 файлу програми
    char name[24] = {};
};

void set_store(const char* path);   // де зберігати "Always allow" (викликає apps)
void for_program(const char* path, const uint8_t* file, uint64_t size, Set& out);

// Перевірки з системних викликів. Можуть зачекати на відповідь користувача.
bool need_cap(Set& s, uint32_t cap);
bool need_path(Set& s, const char* path, bool write);
bool may_list(Set& s, const char* path);      // перелік теки: також "по дорозі" до дозволеної
bool is_protected(const char* path);          // тека налаштувань Zoria
bool can_see(const Set& s, const char* path);  // без запиту: чи можна дізнатися, що файл існує

// Діалог запиту (малює apps). answer: 1 — once, 2 — always, 3 — deny.
struct Request { char who[24]; char what[120]; volatile int answer; volatile bool active; };
using Hook = void (*)();
void set_dialog_hook(Hook show);
Request& request();

// Для команди perms у терміналі.
void list_saved(void (*line)(const char* text));
int  forget(const char* name);                 // "all" — усе; повертає скільки рядків прибрано
void describe(const Set& s, char* out, int cap);

} // namespace perms
