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

/* Режими SYS_OPEN */
#define OPEN_READ    0
#define OPEN_WRITE   1   /* створити або обрізати до нуля */
#define OPEN_APPEND  2   /* створити, писати в кінець     */

#define STDIN  0
#define STDOUT 1
#define STDERR 2

#endif
