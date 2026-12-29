# zcc — компілятор C для Zoria OS

zcc — це TinyCC (https://repo.or.cz/tinycc.git, коміт у файлі UPSTREAM),
зібраний для Зорі. Ліцензія — GNU LGPL 2.1 (файл COPYING); автори TinyCC —
Fabrice Bellard і учасники проєкту.

Зміни для Зорі (позначені в коді словом ZORIA):
- config.h: шляхи /initrd/lib/zcc, /initrd/include, /initrd/lib; без dlopen, семафорів, backtrace, bcheck;
- tcc.h: у Зорі вимкнено -run;
- libtcc.c: програми завжди статичні;
- tccpp.c: макрос __zoria__;
- tcc.c: назва zcc у довідці й версії.
