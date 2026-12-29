/* zcc — компілятор C для Зорі, зібраний з TinyCC (LGPL 2.1, див. COPYING і ZORIA.md). */
#define TCC_VERSION "0.9.28rc"
#define TCC_TARGET_X86_64 1
#define CONFIG_TCC_STATIC 1          /* немає dlopen */
#define CONFIG_TCC_SEMLOCK 0         /* один потік */
#define CONFIG_TCC_BACKTRACE 0
#define CONFIG_TCC_BCHECK 0
#define CONFIG_TCC_PREDEFS 1
#define CONFIG_ZORIA 1               /* програми Зорі: статичні, без інтерпретатора */
#ifndef CONFIG_TCCDIR
# define CONFIG_TCCDIR "/initrd/lib/zcc"
#endif
#ifndef CONFIG_ZORIA_ROOT
# define CONFIG_ZORIA_ROOT "/initrd"
#endif
#define CONFIG_TCC_SYSINCLUDEPATHS "{B}/include:" CONFIG_ZORIA_ROOT "/include"
#define CONFIG_TCC_LIBPATHS "{B}:" CONFIG_ZORIA_ROOT "/lib"
#define CONFIG_TCC_CRTPREFIX CONFIG_ZORIA_ROOT "/lib"
#define CONFIG_TCC_ELFINTERP "-"
