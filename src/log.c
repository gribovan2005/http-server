#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

static int log_fd = -1;
static int log_min = LOG_INFO;
static int log_err = 0;
static char log_path[PATH_MAX];
static char proc_name[16] = "master";

static const char *level_names[] = { "DEBUG", "INFO", "WARN", "ERROR" };

static void write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        buf += n;
        len -= (size_t)n;
    }
}

int log_open(const char *path, int level, int to_stderr)
{
    log_min = level;
    log_err = to_stderr;
    snprintf(log_path, sizeof log_path, "%s", path);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0)
        return -1;
    log_fd = fd;
    return 0;
}

int log_reopen(void)
{
    if (log_fd < 0)
        return -1;
    int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0)
        return -1;
    dup2(fd, log_fd);
    close(fd);
    return 0;
}

void log_close(void)
{
    if (log_fd >= 0)
        close(log_fd);
    log_fd = -1;
}

void log_set_name(const char *name)
{
    snprintf(proc_name, sizeof proc_name, "%s", name);
}

int log_level_parse(const char *s)
{
    if (!strcasecmp(s, "debug"))
        return LOG_DEBUG;
    if (!strcasecmp(s, "info"))
        return LOG_INFO;
    if (!strcasecmp(s, "warn"))
        return LOG_WARN;
    if (!strcasecmp(s, "error"))
        return LOG_ERROR;
    return -1;
}

int log_enabled(int level)
{
    return level >= log_min;
}

void log_msg(int level, const char *fmt, ...)
{
    if (level < log_min)
        return;

    static time_t cached_sec = -1;
    static char cached[32];
    char buf[2048];
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    if (ts.tv_sec != cached_sec) {
        struct tm tm;
        localtime_r(&ts.tv_sec, &tm);
        strftime(cached, sizeof cached, "%Y-%m-%d %H:%M:%S", &tm);
        cached_sec = ts.tv_sec;
    }

    size_t n = (size_t)snprintf(buf, sizeof buf, "%s", cached);
    n += (size_t)snprintf(buf + n, sizeof buf - n, ".%03ld [%-5s] [%s] ",
                          ts.tv_nsec / 1000000, level_names[level], proc_name);

    size_t avail = sizeof buf - n - 1;
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf + n, avail, fmt, ap);
    va_end(ap);
    if (m < 0)
        m = 0;
    if ((size_t)m >= avail)
        m = (int)avail - 1;
    n += (size_t)m;
    buf[n++] = '\n';

    if (log_fd >= 0)
        write_all(log_fd, buf, n);
    if (log_err || log_fd < 0)
        write_all(STDERR_FILENO, buf, n);
}
