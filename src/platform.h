/* Platform abstraction for rapidc compiler and runtime.
   Hosted builds use POSIX on Linux and the Win32 API on Windows.
   Freestanding/baremetal targets provide their own implementations. */
#ifndef RAPIDC_PLATFORM_H
#define RAPIDC_PLATFORM_H

#if defined(_WIN32) && !defined(__USE_MINGW_ANSI_STDIO)
#define __USE_MINGW_ANSI_STDIO 1
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include "rc_types.h"

/* Windows (MinGW/MSVC) has no PATH_MAX; a fixed large buffer is enough. */
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <direct.h>
#include <fcntl.h>
#include <sys/stat.h>

static inline void plat_win_errno(DWORD err) {
    switch (err) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND: errno = ENOENT; break;
        case ERROR_ACCESS_DENIED: errno = EACCES; break;
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS: errno = EEXIST; break;
        case ERROR_INVALID_HANDLE: errno = EBADF; break;
        default: errno = EIO; break;
    }
}

/* ---- low-level file I/O (io:: runtime) ------------------------------- */
static inline long plat_open(const char *path, long flags, long mode) {
    (void)mode;
    DWORD access = GENERIC_READ;
    if ((flags & 3) == 1) access = GENERIC_WRITE;
    else if ((flags & 3) == 2) access = GENERIC_READ | GENERIC_WRITE;
    if (flags & 0x400) access |= FILE_APPEND_DATA;  /* O_APPEND */
    DWORD disp = OPEN_EXISTING;
    if (flags & 0x200) disp = CREATE_ALWAYS;        /* O_TRUNC */
    else if (flags & 0x40) {                         /* O_CREAT */
        if (flags & 0x80) disp = CREATE_NEW;        /* O_EXCL */
        else disp = OPEN_ALWAYS;
    }
    if ((flags & 0x400) && (flags & 0x200)) disp = CREATE_ALWAYS; /* APPEND+TRUNC */
    HANDLE h = CreateFileA(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, disp, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { plat_win_errno(GetLastError()); return -1; }
    if (flags & 0x400) {
        LARGE_INTEGER zero; zero.QuadPart = 0;
        SetFilePointerEx(h, zero, NULL, FILE_END);
    }
    return (long)(intptr_t)h;
}
static inline long plat_read(long fd, void *buf, long count) {
    DWORD got = 0;
    if (!ReadFile((HANDLE)(intptr_t)fd, buf, (DWORD)count, &got, NULL)) {
        plat_win_errno(GetLastError());
        return -1;
    }
    return (long)got;
}
static inline long plat_write(long fd, const void *buf, long count) {
    DWORD got = 0;
    if (!WriteFile((HANDLE)(intptr_t)fd, buf, (DWORD)count, &got, NULL)) {
        plat_win_errno(GetLastError());
        return -1;
    }
    return (long)got;
}
static inline long plat_close(long fd) {
    if (!CloseHandle((HANDLE)(intptr_t)fd)) { plat_win_errno(GetLastError()); return -1; }
    return 0;
}
static inline void plat_sleep_ms(long ms) { Sleep((DWORD)ms); }

/* ---- terminal / filesystem helpers ----------------------------------- */
static inline int plat_stderr_isatty(void) { return _isatty(_fileno(stderr)); }

static inline int plat_access_ro(const char *path) {
    return _access(path, 4) == 0; /* 4 = readable */
}

static inline int plat_access_x(const char *path) {
    if (_access(path, 0) == 0) return 1;
    char buf[PATH_MAX + 8];
    if (snprintf(buf, sizeof(buf), "%s.exe", path) < (int)sizeof(buf))
        return _access(buf, 0) == 0;
    return 0;
}

static inline int plat_unlink(const char *path) { return _unlink(path); }
static inline int plat_mkdir(const char *path) { return _mkdir(path); }
static inline char *plat_getcwd(char *buf, size_t sz) { return _getcwd(buf, (int)sz); }

static inline int plat_realpath(const char *path, char *out, size_t outsz) {
    return _fullpath(out, path, outsz) != NULL;
}

/* ---- stderr muting (printf-like probes) ------------------------------- */
static inline long plat_mute_stderr(void) {
    long saved = _dup(2);
    int fd = _open("NUL", _O_WRONLY);
    if (fd >= 0) { _dup2(fd, 2); _close(fd); }
    return saved;
}
static inline void plat_unmute_stderr(long saved) {
    fflush(stderr);
    if (saved >= 0) { _dup2((int)saved, 2); _close((int)saved); }
}

/* ---- process spawn/wait ---------------------------------------------- */
static inline void plat_win_append(char *out, size_t outsz, size_t *pos, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (*pos + 1 < outsz) out[(*pos)++] = s[i];
}
static inline int plat_run_argv(int argc, char **argv) {
    if (argc <= 0) return 1;
    size_t cap = 256;
    for (int i = 0; i < argc; i++) cap += strlen(argv[i]) * 2 + 8;
    char *line = (char *)malloc(cap);
    if (!line) return 1;
    size_t pos = 0;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (i > 0) plat_win_append(line, cap, &pos, " ", 1);
        int need_q = (*a == '\0');
        for (const char *p = a; *p; p++)
            if (*p == ' ' || *p == '\t' || *p == '"') { need_q = 1; break; }
        if (!need_q) {
            plat_win_append(line, cap, &pos, a, strlen(a));
        } else {
            plat_win_append(line, cap, &pos, "\"", 1);
            size_t bs = 0;
            for (const char *p = a; *p; p++) {
                if (*p == '\\') { bs++; continue; }
                if (*p == '"') {
                    for (size_t k = 0; k < bs * 2 + 1; k++) plat_win_append(line, cap, &pos, "\\", 1);
                    plat_win_append(line, cap, &pos, "\"", 1);
                    bs = 0;
                    continue;
                }
                while (bs > 0) { plat_win_append(line, cap, &pos, "\\", 1); bs--; }
                plat_win_append(line, cap, &pos, p, 1);
            }
            for (size_t k = 0; k < bs * 2; k++) plat_win_append(line, cap, &pos, "\\", 1);
            plat_win_append(line, cap, &pos, "\"", 1);
        }
    }
    line[pos] = '\0';

    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    int rc = 1;
    if (!CreateProcessA(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        fprintf(stderr, "rapidc: cannot run %s: error %lu\n", argv[0],
                (unsigned long)GetLastError());
    } else {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        rc = (code == 0) ? 0 : 1;
    }
    free(line);
    return rc;
}

#else /* POSIX */

#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/wait.h>

static inline long plat_open(const char *path, long flags, long mode) {
    return (long)open(path, (int)flags, (mode_t)mode);
}
static inline long plat_read(long fd, void *buf, long count) {
    return (long)read((int)fd, buf, (size_t)count);
}
static inline long plat_write(long fd, const void *buf, long count) {
    return (long)write((int)fd, buf, (size_t)count);
}
static inline long plat_close(long fd) {
    return (long)close((int)fd);
}
static inline void plat_sleep_ms(long ms) { usleep((useconds_t)ms * 1000); }

static inline int plat_stderr_isatty(void) { return isatty(fileno(stderr)); }

static inline int plat_access_ro(const char *path) { return access(path, R_OK) == 0; }
static inline int plat_access_x(const char *path) { return access(path, X_OK) == 0; }
static inline int plat_unlink(const char *path) { return unlink(path); }
static inline int plat_mkdir(const char *path) { return mkdir(path, 0755); }
static inline char *plat_getcwd(char *buf, size_t sz) { return getcwd(buf, sz); }

static inline int plat_realpath(const char *path, char *out, size_t outsz) {
    char tmp[PATH_MAX];
    if (strlen(path) >= sizeof(tmp)) return 0;
    if (!realpath(path, tmp)) return 0;
    if (strlen(tmp) >= outsz) return 0;
    snprintf(out, outsz, "%s", tmp);
    return 1;
}

static inline long plat_mute_stderr(void) {
    fflush(stderr);
    long saved = dup(2);
    int fd = open("/dev/null", O_WRONLY);
    if (fd >= 0) { dup2(fd, 2); close(fd); }
    return saved;
}
static inline void plat_unmute_stderr(long saved) {
    fflush(stderr);
    if (saved >= 0) { dup2((int)saved, 2); close((int)saved); }
}

static inline int plat_run_argv(int argc, char **argv) {
    (void)argc;
    pid_t pid = fork();
    if (pid < 0) {
        perror("rapidc: fork");
        return 1;
    }
    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "rapidc: cannot run %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) { perror("rapidc: waitpid"); return 1; }
    }
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

#endif /* _WIN32 */

/* ---- helpers shared by both platforms -------------------------------- */

/* Directory part of `path`, matching dirname(). Accepts '/' and '\'. */
static inline void plat_dirname(const char *path, char *out, size_t outsz) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s", path ? path : "");
    size_t n = strlen(tmp);
    while (n > 1 && (tmp[n - 1] == '/' || tmp[n - 1] == '\\')) tmp[--n] = '\0';
    char *slash = NULL;
    for (char *p = tmp; *p; p++)
        if (*p == '/' || *p == '\\') slash = p;
    if (!slash) {
        snprintf(out, outsz, ".");
    } else if (slash == tmp) {
        snprintf(out, outsz, "/");
    } else {
        *slash = '\0';
        snprintf(out, outsz, "%s", tmp);
    }
}

static inline int plat_is_abs_path(const char *p) {
    if (!p || !*p) return 0;
    if (p[0] == '/' || p[0] == '\\') return 1;
    if (((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':')
        return 1;
    return 0;
}

/* Directory containing the running executable. */
static inline void plat_exe_dir(char *buf, size_t bufsz) {
    char path[PATH_MAX];
#if defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, path, (DWORD)sizeof(path));
    if (n == 0 || n >= sizeof(path)) {
        snprintf(buf, bufsz, ".");
        return;
    }
    plat_dirname(path, buf, bufsz);
#else
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0) {
        snprintf(buf, bufsz, ".");
        return;
    }
    path[n] = '\0';
    plat_dirname(path, buf, bufsz);
#endif
}

static inline char plat_path_sep(void) {
#if defined(_WIN32)
    return ';';
#else
    return ':';
#endif
}

/* Read-only FILE* over an in-memory buffer (fmemopen does not exist on
   Windows). The returned stream must be closed with fclose(). */
static inline FILE *plat_fmemopen(const char *data, size_t len) {
#if defined(_WIN32)
    FILE *f = tmpfile();
    if (!f) return NULL;
    if (len > 0 && fwrite(data, 1, len, f) != len) { fclose(f); return NULL; }
    rewind(f);
    return f;
#else
    return fmemopen((void *)data, len, "r");
#endif
}

/* Creates a unique temp file with `suffix` and writes its path into buf.
   Returns 1 on success, 0 on failure. */
static inline int plat_make_tmp(char *buf, size_t bufsz, const char *suffix) {
#if defined(_WIN32)
    char dir[MAX_PATH + 1];
    DWORD n = GetTempPathA((DWORD)sizeof(dir), dir);
    if (n == 0 || n >= sizeof(dir)) snprintf(dir, sizeof(dir), ".");
    static unsigned counter = 0;
    for (int attempt = 0; attempt < 256; attempt++) {
        unsigned c = counter++;
        int len = snprintf(buf, bufsz, "%srapidc_%lu_%u%s", dir,
                           (unsigned long)GetCurrentProcessId(), c, suffix);
        if (len < 0 || (size_t)len >= bufsz) return 0;
        HANDLE h = CreateFileA(buf, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, NULL);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            return 1;
        }
        if (GetLastError() != ERROR_FILE_EXISTS) break;
    }
    return 0;
#else
    int len = snprintf(buf, bufsz, "/tmp/rapidc_XXXXXX%s", suffix);
    if (len < 0 || (size_t)len >= bufsz) return 0;
    int fd = mkstemps(buf, (int)strlen(suffix));
    if (fd < 0) return 0;
    close(fd);
    return 1;
#endif
}

/* strtok_r replacement that also exists on Windows toolchains. */
static inline char *plat_strtok_r(char *s, const char *sep, char **ctx) {
    char *p = s ? s : *ctx;
    if (!p) return NULL;
    p += strspn(p, sep);
    if (!*p) { *ctx = NULL; return NULL; }
    char *e = p + strcspn(p, sep);
    if (*e) *e++ = '\0';
    *ctx = e;
    return p;
}

#endif /* RAPIDC_PLATFORM_H */
