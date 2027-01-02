/* Системні виклики Zoria — спільний файл для ядра і бібліотеки libc.
 *
 * Виклик: номер у rax, аргументи в rdi, rsi, rdx, r10, r8; інструкція int 0x80;
 * результат повертається в rax (від'ємне число — помилка).
 * Це НЕ системні виклики Linux: набір і номери власні. */
#ifndef ZORIA_ABI_SYSCALLS_H
#define ZORIA_ABI_SYSCALLS_H

#define SYS_EXIT     0   /* (int code)                                  */
#define SYS_WRITE    1   /* (int fd, const void* buf, size_t len) -> n  */
#define SYS_READ     2   /* (int fd, void* buf, size_t len) -> n        */
#define SYS_OPEN     3   /* (const char* path, int mode) -> fd          */
#define SYS_CLOSE    4   /* (int fd)                                    */
#define SYS_SBRK     5   /* (long increment) -> стара межа купи         */
#define SYS_TIME     6   /* () -> секунд від 1970-01-01 UTC             */
#define SYS_SLEEP    7   /* (unsigned ms)                               */
#define SYS_UPTIME   8   /* () -> мілісекунд від старту системи         */
#define SYS_GETPID   9   /* () -> номер потоку програми                 */
#define SYS_LISTDIR 10   /* (const char* path, char* buf, size_t len)   */
#define SYS_MKDIR   11   /* (const char* path)                          */
#define SYS_REMOVE  12   /* (const char* path)                          */
#define SYS_STAT    13   /* (const char* path, unsigned long out[2])    */

/* Вікна програм (одне вікно на програму). Піксель = 0x00RRGGBB. */
#define SYS_WIN_CREATE  14  /* (const char* title, int w, int h) -> 0 або помилка  */
#define SYS_WIN_PRESENT 15  /* (const uint32_t* pixels, x, y, w, h): показати частину
                               буфера розміром з вікно (рядок = ширина вікна)       */
#define SYS_WIN_EVENT   16  /* (struct zevent* out, int timeout_ms) -> 1 подія, 0 немає;
                               timeout -1 — чекати скільки завгодно                  */
#define SYS_WIN_CLOSE   17  /* ()                                                     */
#define SYS_SPAWN       18  /* (const char* path, const char* args) -> 0: запустити програму
                               окремо (без терміналу), як з меню                     */
#define SYS_WIN_RESIZABLE 19 /* (int min_w, int min_h): вікно можна тягнути за кут;
                               новий розмір приходить подією EV_RESIZE               */
#define SYS_WIFI_NETWORK 20  /* (int index, struct zwifi_net* out) -> 0: мережа зі списку пошуку */
#define SYS_WIFI_CONNECT 21  /* (int index, const char* password) -> 0: почати підключення   */

/* Мережа (TCP-клієнт). IP-адреса — 4 байти a.b.c.d у тому ж порядку. */
#define SYS_NET_RESOLVE 22   /* (const char* name, unsigned char ip[4]) -> 0 або NET_E_* */
#define SYS_TCP_CONNECT 23   /* (const unsigned char ip[4], int port, int timeout_ms) -> номер з'єднання */
#define SYS_TCP_SEND    24   /* (int s, const void* buf, long len) -> скільки відправлено */
#define SYS_TCP_RECV    25   /* (int s, void* buf, long len, int timeout_ms) -> байтів; 0 — сервер закрив; -5 — нічого за час */
#define SYS_TCP_CLOSE   26   /* (int s)                                                 */
#define SYS_SEEK        27   /* (int fd, long offset, int whence) -> нове місце у файлі */
#define SYS_GETCWD      28   /* (char* buf, size_t len) -> довжина; поточна тека програми */
#define SYS_RUN         29   /* (const char* path, const char* args, const char* out) -> номер завдання:
                                запустити програму, її вивід (stdout і stderr) писати у файл out */
#define SYS_RUN_WAIT    30   /* (int job, int timeout_ms) -> код виходу або RUN_STILL (ще працює) */
#define RUN_STILL     -100
#define SYS_AUDIO_WRITE 31   /* (const void* pcm, long len) -> байтів: 48 кГц, 16 біт, стерео (L, R, L, R...);
                                чекає, поки звільниться місце; E_BUSY — грає інша програма; E_FAIL — звуку немає */
#define SYS_AUDIO_VOLUME 32  /* (int volume 0..100 або -1) -> поточна гучність */
#define SYS_AUDIO_READ  33   /* (void* pcm, long len, int nowait) -> байтів з мікрофона (48 кГц, 16 біт, стерео);
                                pcm = 0 — вимкнути мікрофон; 0 — за секунду нічого не записалось;
                                nowait = 1 — не чекати: лише те, що вже записано (можливо 0) */
#define SYS_STAT2       34   /* (path, unsigned long out[4]) -> 0; out: розмір, тека?, змінено, створено (unix, 0 — невідомо) */
#define SYS_RENAME      35   /* (from, to) -> 0; лише в межах одного диска (інакше E_FAIL — копіювати) */
#define SYS_TZ          36   /* () -> зсув місцевого часу від UTC у хвилинах (з літнім часом) */
#define SYS_WIFI_SAVED  37   /* (int index, char ssid[33]) -> 0: назва відомої мережі */
#define SYS_WIFI_SAVE   38   /* (const char* ssid, const char* password) -> 0: запам'ятати / змінити пароль */
#define SYS_SCREEN_GRAB 39   /* (uint32_t* px, x, y, w, h | 1<<20 курсор) -> 0 кадр, 1 — зупинитись; лише під час запису,
                                який почав користувач (панель знімків) */
#define SYS_REC_DONE    40   /* (int ok, const char* message) -> 0: запис закінчено */
#define SYS_EJECT       42   /* (const char* mount) -> 0; безпечно вийняти флешку чи SD-картку (usb0p1, sd0...) */
#define SYS_DISK_SPACE  41   /* (const char* mount, unsigned long out[3]) -> 0; out: усього байтів, вільно, чи можна писати */
#define E_BUSY -7

struct zwifi_net {
    char ssid[33];
    int rssi;        /* дБм */
    int secured;     /* потрібен пароль */
    int saved;       /* пароль уже збережено */
};

/* Пісочниця: програмі це не дозволено (користувач відмовив або тека захищена) */
#define E_DENIED -6

/* Чому SYS_NET_RESOLVE не знайшов адресу */
#define NET_E_OFFLINE -10   /* мережу не налаштовано (немає Wi-Fi або DHCP) */
#define NET_E_NONAME  -11   /* сервер DNS відповів: такого імені немає */
#define NET_E_NOREPLY -12   /* сервер DNS не відповідає */

/* Події вікна */
#define EV_MOUSE_MOVE 1
#define EV_MOUSE_DOWN 2
#define EV_MOUSE_UP   3
#define EV_KEY        4   /* key: символ ASCII або KEY_UP... */
#define EV_CLOSE      5   /* натиснули хрестик */
#define EV_RESIZE     6   /* x, y — нова ширина й висота вмісту; перемалюйте все    */
#define EV_WHEEL      7   /* колесо миші: key — кроки (>0 — від себе, вгору), x, y — курсор */

#define KEY_UP    0x100
#define KEY_DOWN  0x101
#define KEY_LEFT  0x102
#define KEY_RIGHT 0x103
#define KEY_HOME  0x104
#define KEY_END   0x105
#define KEY_DEL   0x106
#define KEY_F1    0x109   /* F1..F12 = KEY_F1 .. KEY_F1+11 */
#define KEY_F2    0x10A
#define KEY_PGUP  0x107
#define KEY_PGDN  0x108
/* Клавіша дає літеру (а не керування чи стрілку): ASCII, Latin-1 або кирилиця. */
#define KEY_IS_CHAR(k) (((k) >= 32 && (k) < 127) || ((k) >= 0xA0 && (k) < 0x100) || (k) >= 0x400)

struct zevent {
    int type;
    int x, y;        /* курсор у координатах вмісту вікна */
    int buttons;     /* біт 0 — ліва, біт 1 — права */
    int key;
};

#define WIN_MAX_W 1000
#define WIN_MAX_H 680

/* Режими SYS_OPEN */
#define OPEN_READ    0
#define OPEN_WRITE   1   /* створити або обрізати до нуля */
#define OPEN_APPEND  2   /* створити, писати в кінець     */

#define STDIN  0
#define STDOUT 1
#define STDERR 2

#endif
