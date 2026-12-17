#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "runtime/weft_runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WEFT_LOG_MSG_MAX 1024

struct weft_log {
    pthread_mutex_t mu;
    int fd;
    int owns_fd;
};

#define WEFT_LOG_FORK_SLOTS 256u
static weft_log *g_log_slots[WEFT_LOG_FORK_SLOTS];

static void log_slot_add(weft_log *log)
{
    size_t i;
    for (i = 0; i < WEFT_LOG_FORK_SLOTS; i++) {
        weft_log *expected = NULL;
        if (__atomic_compare_exchange_n(&g_log_slots[i], &expected, log, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
            return;
    }
}

static void log_slot_remove(weft_log *log)
{
    size_t i;
    for (i = 0; i < WEFT_LOG_FORK_SLOTS; i++) {
        if (__atomic_load_n(&g_log_slots[i], __ATOMIC_ACQUIRE) == log) {
            weft_log *expected = log;
            __atomic_compare_exchange_n(&g_log_slots[i], &expected, NULL, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_ACQUIRE);
            return;
        }
    }
}

void weft_log_after_fork(void)
{
    size_t i;
    for (i = 0; i < WEFT_LOG_FORK_SLOTS; i++) {
        weft_log *log = __atomic_load_n(&g_log_slots[i], __ATOMIC_ACQUIRE);
        if (log != NULL)
            pthread_mutex_init(&log->mu, NULL);
    }
}

static void write_err(char *errbuf, size_t errlen, const char *fmt, ...)
{
    va_list ap;

    if (!errbuf || errlen == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(errbuf, errlen, fmt, ap);
    va_end(ap);
    errbuf[errlen - 1] = '\0';
}

int weft_log_open(weft_log **out, const char *path, char *errbuf, size_t errlen)
{
    weft_log *log;
    int fd;

    if (errbuf && errlen > 0)
        errbuf[0] = '\0';
    if (!out)
        return WEFT_ERR_INVALID;
    *out = NULL;

    log = (weft_log *)calloc(1, sizeof(*log));
    if (!log) {
        write_err(errbuf, errlen, "weft_log: out of memory");
        return WEFT_ERR_NOMEM;
    }
    if (pthread_mutex_init(&log->mu, NULL) != 0) {
        free(log);
        write_err(errbuf, errlen, "weft_log: cannot initialize log mutex");
        return WEFT_ERR_NOMEM;
    }

    if (path && path[0] != '\0') {
        fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) {
            write_err(errbuf, errlen,
                      "weft_log: cannot open log file '%s': %s", path,
                      strerror(errno));
            pthread_mutex_destroy(&log->mu);
            free(log);
            return WEFT_ERR_IO;
        }
        log->fd = fd;
        log->owns_fd = 1;
    } else {
        log->fd = STDERR_FILENO;
        log->owns_fd = 0;
    }

    log_slot_add(log);
    *out = log;
    return WEFT_OK;
}

void weft_log_close(weft_log *log)
{
    if (!log)
        return;
    log_slot_remove(log);
    pthread_mutex_lock(&log->mu);
    if (log->owns_fd && log->fd >= 0) {
        (void)close(log->fd);
        log->fd = -1;
    }
    pthread_mutex_unlock(&log->mu);
    pthread_mutex_destroy(&log->mu);
    free(log);
}

static int write_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return WEFT_ERR_IO;
        }
        if (n == 0)
            return WEFT_ERR_IO;
        off += (size_t)n;
    }
    return WEFT_OK;
}

int weft_log_write_v(weft_log *log, const char *fmt, va_list ap)
{
    char body[WEFT_LOG_MSG_MAX];
    char line[WEFT_LOG_MSG_MAX + 16];
    int n;
    size_t body_len;
    size_t line_len;
    int status;

    if (!log || !fmt)
        return WEFT_ERR_INVALID;

    n = vsnprintf(body, sizeof(body), fmt, ap);
    if (n < 0)
        return WEFT_ERR_INVALID;
    body_len = (size_t)n < sizeof(body) ? (size_t)n : sizeof(body) - 1;
    body[body_len] = '\0';

    if (body_len > 0 && body[body_len - 1] == '\n')
        n = snprintf(line, sizeof(line), "[weft] %s", body);
    else
        n = snprintf(line, sizeof(line), "[weft] %s\n", body);
    if (n < 0)
        return WEFT_ERR_IO;
    line_len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;

    pthread_mutex_lock(&log->mu);
    if (log->fd < 0) {
        status = WEFT_ERR_IO;
    } else {
        status = write_all(log->fd, line, line_len);
    }
    pthread_mutex_unlock(&log->mu);
    return status;
}

int weft_log_write(weft_log *log, const char *fmt, ...)
{
    va_list ap;
    int status;

    if (!log || !fmt)
        return WEFT_ERR_INVALID;
    va_start(ap, fmt);
    status = weft_log_write_v(log, fmt, ap);
    va_end(ap);
    return status;
}
