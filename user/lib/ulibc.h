#ifndef MALIX_ULIBC_H
#define MALIX_ULIBC_H

#include <malix/syscall.h>
#include <malix/types.h>

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

/* Syscall wrappers */
void    exit(int code) __attribute__((noreturn));
pid_t   fork(void);
int     exec(const char *path, char *const argv[]);
pid_t   waitpid(pid_t pid, int *status);
pid_t   getpid(void);
void    yield(void);
void    msleep(uint64_t ms);

ssize_t read(int fd, void *buf, size_t count);
ssize_t write(int fd, const void *buf, size_t count);
int     open(const char *path, uint32_t flags);
int     close(int fd);
int     stat(const char *path, struct malix_stat *st);
int     readdir(int fd, uint32_t index, struct malix_dirent *de);
int     mkdir(const char *path);
int     unlink(const char *path);
int     chdir(const char *path);
int     getcwd(char *buf, size_t size);
int     dup2(int oldfd, int newfd);
int     pipe(int fds[2]);

int     uname(struct malix_utsname *u);
int     ps(struct malix_procinfo *buf, int max_count);
int     meminfo(struct malix_meminfo *mi);
int64_t uptime_ms(void);
int     reboot(uint32_t cmd);

/* Minimal libc utilities */
void   *memcpy(void *dst, const void *src, size_t n);
void   *memmove(void *dst, const void *src, size_t n);
void   *memset(void *dst, int c, size_t n);
size_t  strlen(const char *s);
int     strcmp(const char *a, const char *b);
int     strncmp(const char *a, const char *b, size_t n);
char   *strcpy(char *dst, const char *src);
char   *strncpy(char *dst, const char *src, size_t n);
char   *strchr(const char *s, int c);
int     atoi(const char *s);

void    putchar(char c);
void    puts(const char *s);
void    dprintf(int fd, const char *fmt, ...);
void    printf(const char *fmt, ...);

#endif /* MALIX_ULIBC_H */
