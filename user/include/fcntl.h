#ifndef _FCNTL_H
#define _FCNTL_H
#include <sys/types.h>
/* Біт 0x100000 відрізняє ці прапорці від старих режимів Zoria (OPEN_READ / OPEN_WRITE / OPEN_APPEND). */
#define O_RDONLY   0x100000
#define O_WRONLY   0x100001
#define O_RDWR     0x100002
#define O_ACCMODE  3
#define O_CREAT    0x100040
#define O_EXCL     0x100080
#define O_TRUNC    0x100200
#define O_APPEND   0x100400
#define O_NONBLOCK 0
#define O_BINARY   0
#define O_TEXT     0
#define O_CLOEXEC  0
int open(const char* path, int flags, ...);
int creat(const char* path, mode_t mode);
#endif
