#ifndef _UNISTD_H
#define _UNISTD_H
#include <sys/types.h>
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4
long   read(int fd, void* buf, size_t len);
long   write(int fd, const void* buf, size_t len);
int    close(int fd);
off_t  lseek(int fd, off_t off, int whence);
int    unlink(const char* path);
int    rmdir(const char* path);
int    access(const char* path, int mode);
char*  getcwd(char* buf, size_t size);
int    chdir(const char* path);
int    getpid(void);
int    isatty(int fd);
unsigned sleep(unsigned seconds);
int    usleep(unsigned long usec);
void*  sbrk(long inc);
extern char** environ;
int    execvp(const char* file, char* const argv[]);
#endif
