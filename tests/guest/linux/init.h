/*
 * What the /init programs of the Linux tests share: a Linux program
 * without a C library, which makes its system calls itself.
 *
 * Copyright (c) 2026 A7om
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A program defines PROGRAM, its name in the kernel log, before it includes
 * this file, and init_main(), where it starts. It is the whole of its
 * executable, so the functions are here and not in an object of their own.
 */

#ifndef INIT_H
#define INIT_H

typedef unsigned long u64;
typedef long s64;
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;

/* The asm-generic system call numbers, which arm64 has */
#define SYS_ioctl           29
#define SYS_mkdirat         34
#define SYS_umount2         39
#define SYS_mount           40
#define SYS_openat          56
#define SYS_close           57
#define SYS_read            63
#define SYS_write           64
#define SYS_pread64         67
#define SYS_pwrite64        68
#define SYS_ppoll           73
#define SYS_sync            81
#define SYS_fsync           82
#define SYS_exit            93
#define SYS_nanosleep       101
#define SYS_reboot          142
#define SYS_socket          198
#define SYS_bind            200
#define SYS_sendto          206
#define SYS_recvfrom        207
#define SYS_setsockopt      208
#define SYS_finit_module    273

#define AT_FDCWD            (-100)
#define O_RDONLY            0
#define O_WRONLY            1
#define O_RDWR              2
#define O_TRUNC             01000
#define O_CLOEXEC           02000000

#define REBOOT_MAGIC1       0xfee1deadL
#define REBOOT_MAGIC2       0x28121969L
#define REBOOT_RESTART      0x01234567L
#define REBOOT_POWER_OFF    0x4321fedcL

/* Where the kernel's entry below goes on */
void init_main(void);

static inline s64 syscall6(s64 n, s64 a, s64 b, s64 c, s64 d, s64 e, s64 f)
{
    register s64 x8 __asm__("x8") = n;
    register s64 x0 __asm__("x0") = a;
    register s64 x1 __asm__("x1") = b;
    register s64 x2 __asm__("x2") = c;
    register s64 x3 __asm__("x3") = d;
    register s64 x4 __asm__("x4") = e;
    register s64 x5 __asm__("x5") = f;

    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return x0;
}

#define syscall(n, a, b, c, d) \
    syscall6(n, (s64)(a), (s64)(b), (s64)(c), (s64)(d), 0, 0)

/* The compiler may call these for copies and clears */
void *memcpy(void *dst, const void *src, u64 n)
{
    u8 *d = dst;
    const u8 *s = src;

    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

void *memset(void *dst, int c, u64 n)
{
    u8 *d = dst;

    while (n--) {
        *d++ = (u8)c;
    }
    return dst;
}

static inline u64 length(const char *s)
{
    u64 n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

static inline int starts_with(const char *s, const char *prefix)
{
    while (*prefix) {
        if (*s++ != *prefix++) {
            return 0;
        }
    }
    return 1;
}

/* Where @needle first is in @s, or 0 */
static inline const char *find(const char *s, const char *needle)
{
    for (; *s; s++) {
        if (starts_with(s, needle)) {
            return s;
        }
    }
    return 0;
}

static inline void hex32(char *out, u32 value)
{
    for (int i = 7; i >= 0; i--) {
        out[i] = "0123456789abcdef"[value & 15];
        value >>= 4;
    }
    out[8] = 0;
}

static int kmsg = -1;

/*
 * A line in the kernel log: PROGRAM ": " @a @b. Without its newline the
 * kernel would hold the line back until the next, as one it may continue.
 */
static inline void say(const char *a, const char *b)
{
    static char line[1024];
    const char *parts[] = { "<5>" PROGRAM ": ", a, b, "\n" };
    u64 n = 0;

    for (unsigned i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        for (const char *p = parts[i]; *p && n < sizeof(line) - 1; p++) {
            line[n++] = *p;
        }
    }
    if (kmsg >= 0) {
        syscall(SYS_write, kmsg, line, n, 0);
    }
}

static inline void sleep_ms(s64 ms)
{
    struct { s64 sec, nsec; } step = { ms / 1000, ms % 1000 * 1000000 };

    syscall(SYS_nanosleep, &step, 0, 0, 0);
}

static inline void power(s64 command)
{
    syscall(SYS_sync, 0, 0, 0, 0);
    syscall(SYS_reboot, REBOOT_MAGIC1, REBOOT_MAGIC2, command, 0);
    for (;;) {
        sleep_ms(10);
    }
}

static inline void fail(const char *what)
{
    say("FAILED: ", what);
    power(REBOOT_POWER_OFF);
}

static inline void mount(const char *source, const char *target, const char *type)
{
    syscall(SYS_mkdirat, AT_FDCWD, target, 0755, 0);
    if (syscall6(SYS_mount, (s64)source, (s64)target, (s64)type, 0, 0, 0)) {
        fail(target);
    }
}

static inline int open_file(const char *path, s64 flags)
{
    return syscall(SYS_openat, AT_FDCWD, path, flags | O_CLOEXEC, 0);
}

/* @path's contents, NUL-terminated, in @buf of @size bytes */
static inline void read_file(const char *path, char *buf, u64 size)
{
    int fd = open_file(path, O_RDONLY);
    u64 n = 0;
    s64 got;

    if (fd < 0) {
        fail(path);
    }
    while (n < size - 1 &&
           (got = syscall(SYS_read, fd, buf + n, size - 1 - n, 0)) > 0) {
        n += got;
    }
    buf[n] = 0;
    syscall(SYS_close, fd, 0, 0, 0);
}

static inline void write_file(const char *path, const char *text)
{
    int fd = open_file(path, O_WRONLY | O_TRUNC);
    u64 n = length(text);

    if (fd < 0 || syscall(SYS_write, fd, text, n, 0) != (s64)n ||
        syscall(SYS_fsync, fd, 0, 0, 0)) {
        fail(path);
    }
    syscall(SYS_close, fd, 0, 0, 0);
}

static inline void load_module(const char *path)
{
    int fd = open_file(path, O_RDONLY);

    if (fd < 0 || syscall(SYS_finit_module, fd, "", 0, 0)) {
        fail(path);
    }
    syscall(SYS_close, fd, 0, 0, 0);
    say("loaded ", path);
}

/* Open the kernel log, which say() writes to */
static inline void open_log(void)
{
    /* The kernel mounts devtmpfs on /dev when it is built to */
    kmsg = open_file("/dev/kmsg", O_WRONLY);
    if (kmsg < 0) {
        mount("devtmpfs", "/dev", "devtmpfs");
        kmsg = open_file("/dev/kmsg", O_WRONLY);
    }
}

/* The kernel enters with the stack holding argc, argv and envp, unused */
__asm__(".global _start\n"
        "_start:\n"
        "    bl init_main\n"
        "    b .\n");

#endif /* INIT_H */
