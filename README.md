# Zoria OS v0.18

Власна операційна система з нуля на C++ (не Linux, не Unix).

## Ідеї Зорі (чим вона має відрізнятися)
1. **Об'єкти замість тексту** — команди передають одна одній таблиці з полями, а не рядки.
2. **Програми в пісочниці** — програма бачить лише свою теку і те, що їй дали явно.
3. **Графіка на першому місці** — програми є вікнами; термінал — лише одна з програм.
4. **Українська мова системи** — кирилиця, команди й повідомлення українською.
Ціль — ThinkPad SL500 (Core 2 Duo P9600, 4 ГБ, Intel GMA X4500, BIOS).

## Що вміє
- Завантажується через Limine (BIOS і UEFI), x86_64, higher-half ядро
- Графічний framebuffer: градієнт, власний рендер шрифту 8x8
- Текстова консоль з прокруткою (екран + COM1 для QEMU)
- Назва процесора через CPUID, обсяг RAM з карти пам'яті
- Перелік усіх PCI-пристроїв (відео, диск, USB, мережа)
- v0.2: GDT/IDT, екран kernel panic, PIC, таймер PIT, годинник RTC, клавіатура PS/2, оболонка
- v0.3: менеджер фізичної пам'яті (бітова карта), власні таблиці сторінок
  з правами секцій і NX, купа ядра — працюють new/delete
- v0.4: власний драйвер Intel GM45 — рідні 1280x800 без BIOS
- v0.5: драйвер миші PS/2 (тачпад/трекпоінт), композитор з брудними
  прямокутниками, вікна з перетягуванням і фокусом, термінал у вікні,
  системний монітор, годинник
- v0.5.1: місцевий час Данії (CET/CEST)
- v0.6: витісняюча багатозадачність (round-robin, 100 Гц), потоки ядра,
  оболонка в окремому потоці, падіння потоку не валить систему, команди ps/kill/demo
- v0.7: файли — VFS, initrd (tar), драйвер SATA AHCI, розділи MBR/GPT,
  читання FAT32/FAT16 з довгими іменами; команди ls/cd/cat/pwd/disks/crc
- v0.7.1: історія команд (стрілки), Tab-доповнення, діагностика SATA-портів
- v0.8: запис на диск (AHCI write/flush, 64 КБ за команду), розмітка GPT,
  власна ext2: format, читання і запис, теки, видалення; перевірено e2fsck.
  Команди format/mkdir/touch/rm/cp/df, echo > та >>
- v0.9: режим користувача (кільце 3), TSS, окремий адресний простір для кожної
  програми, завантажувач ELF64, системні виклики int 0x80 (abi/syscalls.h),
  мініатюрна libc (user/), програми на C у /initrd/bin, Ctrl+C
- v0.10: ACPI через uACPI — заряд батареї (панель, System monitor, команда battery),
  poweroff, кнопка живлення вимикає систему, reboot через ACPI
- v0.11: встановлення на диск (`install hd0`): FAT32 на розділі ZORIA BOOT, Limine у MBR;
  оновлення з флешки ZORIAUPD без dd, резервна попередня версія в меню
- v0.11.1: менше навантаження від ACPI (ємність батареї кешується)
- v0.12.1: програма, що відкрила вікно, сама переходить у фон (без &)
- v0.12: вікна для програм (SYS_WIN_*), події миші й клавіатури, бібліотека zgfx;
  програми paint (малювалка, зберігає BMP) і life (гра «Життя»); запуск у фоні через &
- v0.18: мережевий стек (Ethernet, ARP, IPv4, ICMP, UDP, DHCP, DNS, TCP) і драйвер e1000 для QEMU;
  команди net, ping, dns, http; домашня тека /home (Documents, Pictures) на SSD
- v0.17: файловий менеджер files (папки, перегляд тексту і BMP, запуск програм, нова папка,
  видалення, копіювання); автозапуск у Settings (зберігається в /hdXpY/zoria/autostart);
  нова кнопка меню "Zoria"; системний виклик SYS_SPAWN
- v0.16.1: старт без терміналу; терміналів скільки завгодно (меню → Terminal), кожен зі своєю
  оболонкою і консоллю, закриваються хрестиком; програми з меню — без терміналу; kernel panic — на весь екран
- v0.16: меню "Zoria" на верхній панелі (програми, монітор, налаштування, перезапуск, вимкнення);
  вікно Settings: яскравість, частота процесора, затемнення екрана, знос батареї
- v0.15: FPU/SSE для програм (стан зберігається при кожному перемиканні потоків, FXSAVE),
  дробові числа в libz: printf %f/%g, strtod/atof, математика (sqrt, sin, cos, exp, log, pow...);
  програма calc (калькулятор)
- v0.14: USB-миша (EHCI віддає порти UHCI, драйвер UHCI, HID boot protocol), команда usb;
  яскравість: клавіші Fn (ACPI Notify 0x86/0x87), рівні _BCL сортуються, brightness levels
- v0.13.1: яскравість трьома способами (ШІМ GM45, ACPI _BCM, LBPC), brightness info
- v0.13: енергозбереження — частота процесора за навантаженням (SpeedStep, _PDC/_PSS),
  команда cpu, яскравість підсвітки (brightness), затемнення через хвилину простою
  на батареї, стан зношення батареї; прибрано тестові команди і програми

## Програми для Zoria
- `abi/syscalls.h` — номери системних викликів (спільні для ядра і libc)
- `user/lib/libz.c` — libc: printf, malloc, файли, readline
- `user/apps/*.c` — програми; кожна потрапляє в /initrd/bin
- Нова програма: поклади `user/apps/назва.c` і виконай `make`
- `user/include/zgfx.h` — вікно і малювання: gfx_open, gfx_fill_rect, gfx_line, gfx_text, gfx_show
- Цикл віконної програми: `win_event(&ev, -1)` чекає подію (миша, клавіша, хрестик)
- `paint &` — запустити у фоні, термінал лишається вільним
- float і double працюють (з v0.15); математика — `sqrt`, `sin`, `pow`... у `zoria.h`

## Збірка на Debian
```
sudo apt install build-essential nasm xorriso qemu-system-x86 git
make          # перший раз сам завантажить Limine з GitHub
make run      # запуск у QEMU
```

## Запуск на ноутбуці
1. Встав флешку і знайди її назву: `lsblk` (наприклад `/dev/sdb`).
   УВАГА: усе на флешці буде стерто. Перевір назву двічі.
2. `sudo dd if=zoria.iso of=/dev/sdX bs=4M status=progress conv=fsync`
3. На SL500 завантажся з флешки так само, як з Debian.
4. Один раз: `install hd0`, YES. Далі Зоря стартує з SSD без флешки.

## Оновлення без dd
1. Флешка з одним розділом FAT32 і міткою ZORIAUPD (робиться один раз,
   потрібні `sudo apt install parted dosfstools`):
   `sudo parted -s /dev/sdX mklabel msdos mkpart primary fat32 1MiB 100%`
   `sudo mkfs.vfat -F 32 -n ZORIAUPD /dev/sdX1`
2. Для кожної версії скопіюй на неї `build/kernel` і `build/initrd.tar`.
3. На SL500 у меню Limine вибери "Zoria OS - update from USB stick".
   Зоря запише себе на SSD, стара версія лишиться як "previous version".

## Структура
- `src/kernel.cpp` — точка входу `kmain()`, запити до Limine
- `src/framebuffer.*` — малювання пікселів, прямокутників, літер
- `src/console.*` — текстова консоль
- `src/pci.*` — опитування шини PCI через порти 0xCF8/0xCFC
- `src/pmm.*` — фізична пам'ять, `src/vmm.*` — таблиці сторінок, `src/heap.*` — купа і new/delete
- `src/gm45.*` — відеодрайвер, `src/mouse.*` — миша
- `src/gui.*` — композитор і менеджер вікон, `src/apps.*` — Terminal і System monitor
- `src/scheduler.*`, `src/switch.asm` — планувальник і перемикання контексту
- `src/vfs.*`, `src/tarfs.*`, `src/fatfs.*` — файлові системи
- `src/ahci.*`, `src/storage.*` — диски SATA і розділи
- `user/lib/zmath.c` — математичні функції для програм
- `src/net.*` — мережевий стек, `src/e1000.*` — мережева карта QEMU, `src/netdev.hpp` — інтерфейс пристрою
- `src/usb.*` — USB: EHCI→UHCI, миша
- `src/cpufreq.*` — частота процесора, `src/power.*` — затемнення екрана
- `src/userwin.*` — вікна програм користувача (події, показ буфера)
- `src/installer.*` — install/update: FAT32 і завантажувач Limine на диску
- `vendor/limine-bios-hdd.h` — стадії 1–2 Limine (BSD-2-Clause)
- `initrd/` — файли, що потрапляють в initrd
- `src/ext2fs.*` — ext2 (форматування, читання, запис)
- `src/process.*`, `src/syscall.*`, `src/user_entry.asm` — програми і системні виклики
- `src/lib.cpp` — memcpy/memset (стандартної бібліотеки в ядрі немає)
- `linker.ld` — де в пам'яті лежить ядро

Шрифт: font8x8 by Daniel Hepper (Public Domain). Завантажувач: Limine (BSD).
ACPI: uACPI by Daniil Tatianin (MIT, vendor/uacpi/LICENSE).
