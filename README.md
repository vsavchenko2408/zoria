# Zoria OS v0.3

Власна операційна система з нуля на C++ (не Linux, не Unix).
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

## Структура
- `src/kernel.cpp` — точка входу `kmain()`, запити до Limine
- `src/framebuffer.*` — малювання пікселів, прямокутників, літер
- `src/console.*` — текстова консоль
- `src/pci.*` — опитування шини PCI через порти 0xCF8/0xCFC
- `src/pmm.*` — фізична пам'ять, `src/vmm.*` — таблиці сторінок, `src/heap.*` — купа і new/delete
- `src/lib.cpp` — memcpy/memset (стандартної бібліотеки в ядрі немає)
- `linker.ld` — де в пам'яті лежить ядро

Шрифт: font8x8 by Daniel Hepper (Public Domain). Завантажувач: Limine (BSD).
