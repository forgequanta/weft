/* Weft guest executable launcher.
 *
 * Normally invoked by the embedded Weft engine with private arguments:
 *   weft-exec --weft-exec-config-fd=N [--weft-exec-status-fd=M]
 * The config fd carries weft_exec_protocol.h describing engine settings and
 * the exact guest argv/envp; startup happens with a minimal environment.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "weft_engine.h"
#include "weft_exec_protocol.h"

extern char** environ;

#if defined(__NR_pidfd_open)
#define WEFT_EXEC_PIDFD_OPEN __NR_pidfd_open
#elif defined(SYS_pidfd_open)
#define WEFT_EXEC_PIDFD_OPEN SYS_pidfd_open
#endif

static void watchdog_terminate_self(void)
{
    /* Give guest SIGTERM handlers a bounded chance to clean up, then force
     * termination even if the guest ignores or blocks SIGTERM. */
    kill(getpid(), SIGTERM);
    for (int i = 0; i < 10; ++i) {
        struct timespec ts = {0, 100 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    kill(getpid(), SIGKILL);
    _exit(128 + SIGKILL);
}

static void* watchdog_main(void* arg)
{
    pid_t host_pid = (pid_t)(uintptr_t)arg;
    if (host_pid <= 1 || host_pid == getpid())
        return NULL;
#ifdef WEFT_EXEC_PIDFD_OPEN
    int pfd = (int)syscall(WEFT_EXEC_PIDFD_OPEN, host_pid, 0);
    if (pfd >= 0) {
        struct pollfd p = {.fd = pfd, .events = POLLIN};
        for (;;) {
            int r = poll(&p, 1, -1);
            if (r < 0 && errno == EINTR)
                continue;
            break;
        }
        close(pfd);
        watchdog_terminate_self();
        return NULL;
    }
    if (errno == ESRCH) {
        watchdog_terminate_self();
        return NULL;
    }
#endif
    /* Fallback when pidfd_open is unavailable: poll process existence. */
    for (;;) {
        if (kill(host_pid, 0) != 0 && errno == ESRCH)
            break;
        struct timespec ts = {0, 100 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    watchdog_terminate_self();
    return NULL;
}

static int start_host_watchdog(uint32_t host_pid)
{
    if (host_pid <= 1 || (pid_t)host_pid == getpid())
        return 0;
    pthread_t th;
    if (pthread_create(&th, NULL, watchdog_main,
                       (void*)(uintptr_t)(pid_t)host_pid) != 0)
        return -1;
    (void)pthread_detach(th);
    return 0;
}

typedef struct weft_exec_decoded {
    char* target;
    char* libpaths;
    char* argv0;
    char** argv;
    char** envp;
} weft_exec_decoded_t;

typedef struct weft_exec_buf {
    unsigned char* data;
    size_t len;
    size_t cap;
} weft_exec_buf_t;

static int read_all_fd(int fd, weft_exec_buf_t* out)
{
    unsigned char tmp[4096];
    for (;;) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n == 0)
            return 0;
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (out->len + (size_t)n > WEFT_EXEC_PROTO_MAX)
            return -2;
        if (out->len + (size_t)n > out->cap) {
            size_t ncap = out->cap ? out->cap * 2 : 4096;
            while (ncap < out->len + (size_t)n)
                ncap *= 2;
            unsigned char* nd = (unsigned char*)realloc(out->data, ncap);
            if (!nd)
                return -1;
            out->data = nd;
            out->cap = ncap;
        }
        memcpy(out->data + out->len, tmp, (size_t)n);
        out->len += (size_t)n;
    }
}

typedef struct parse_cursor {
    const unsigned char* p;
    size_t left;
} parse_cursor_t;

static const char* take_string(parse_cursor_t* c, size_t len)
{
    if (len + 1 > c->left || c->p[len] != '\0')
        return NULL;
    char* s = (char*)malloc(len + 1);
    if (!s)
        return NULL;
    memcpy(s, c->p, len);
    s[len] = '\0';
    c->p += len + 1;
    c->left -= len + 1;
    return s;
}

static void decoded_free(weft_exec_decoded_t* d)
{
    if (!d)
        return;
    free(d->target);
    free(d->libpaths);
    free(d->argv0);
    if (d->argv) {
        for (uint32_t i = 0; d->argv[i]; ++i)
            free(d->argv[i]);
        free(d->argv);
    }
    if (d->envp) {
        for (uint32_t i = 0; d->envp[i]; ++i)
            free(d->envp[i]);
        free(d->envp);
    }
    memset(d, 0, sizeof(*d));
}

static int decode_config(const unsigned char* data, size_t len,
                         weft_exec_decoded_t* out, int* err_out,
                         uint32_t* stack_size_out, uint32_t* host_pid_out)
{
    if (len < sizeof(weft_exec_proto_header_t)) {
        *err_out = EPROTO;
        return -1;
    }
    weft_exec_proto_header_t h;
    memcpy(&h, data, sizeof(h));
    if (h.magic != WEFT_EXEC_PROTO_MAGIC ||
        h.version != WEFT_EXEC_PROTO_VERSION ||
        h.host_pid == 0 ||
        h.argc == 0 || h.argc > 65536 || h.envc > 65536) {
        *err_out = EPROTO;
        return -1;
    }
    if (stack_size_out)
        *stack_size_out = h.guest_stack_size;
    if (host_pid_out)
        *host_pid_out = h.host_pid;
    parse_cursor_t c = {data + sizeof(h), len - sizeof(h)};
    out->target = (char*)take_string(&c, h.path_len);
    out->libpaths = (char*)take_string(&c, h.libpaths_len);
    out->argv0 = (char*)take_string(&c, h.argv0_len);
    if (!out->target || !out->libpaths || !out->argv0 ||
        !out->target[0]) {
        *err_out = EPROTO;
        return -1;
    }
    out->argv = (char**)calloc((size_t)h.argc + 1, sizeof(char*));
    out->envp = (char**)calloc((size_t)h.envc + 1, sizeof(char*));
    if (!out->argv || !out->envp) {
        *err_out = ENOMEM;
        return -1;
    }
    for (uint32_t i = 0; i < h.argc; ++i) {
        if (c.left < 4) {
            *err_out = EPROTO;
            return -1;
        }
        uint32_t slen;
        memcpy(&slen, c.p, 4);
        c.p += 4;
        c.left -= 4;
        out->argv[i] = (char*)take_string(&c, slen);
        if (!out->argv[i]) {
            *err_out = EPROTO;
            return -1;
        }
    }
    for (uint32_t i = 0; i < h.envc; ++i) {
        if (c.left < 4) {
            *err_out = EPROTO;
            return -1;
        }
        uint32_t slen;
        memcpy(&slen, c.p, 4);
        c.p += 4;
        c.left -= 4;
        out->envp[i] = (char*)take_string(&c, slen);
        if (!out->envp[i]) {
            *err_out = EPROTO;
            return -1;
        }
    }
    if (c.left != 0) {
        *err_out = EPROTO;
        return -1;
    }
    return (int)h.flags;
}

static int parse_fd_arg(const char* arg, const char* name, int* out)
{
    size_t n = strlen(name);
    if (strncmp(arg, name, n) != 0)
        return 0;
    char* end = NULL;
    long v = strtol(arg + n, &end, 10);
    if (end == arg + n || *end != '\0' || v < 0 || v > 1000000)
        return -1;
    *out = (int)v;
    return 1;
}

static void report_error(const char* msg)
{
    if (!msg)
        msg = "unknown error";
    dprintf(STDERR_FILENO, "weft-exec: %s\n", msg);
}

int main(int argc, char** argv)
{
    int config_fd = -1;
    int status_fd = -1;
    for (int i = 1; i < argc; ++i) {
        int r = parse_fd_arg(argv[i], "--weft-exec-config-fd=", &config_fd);
        if (r < 0) {
            report_error("invalid --weft-exec-config-fd");
            return 125;
        }
        if (r == 0) {
            r = parse_fd_arg(argv[i], "--weft-exec-status-fd=", &status_fd);
            if (r < 0) {
                report_error("invalid --weft-exec-status-fd");
                return 125;
            }
        }
        if (r == 0) {
            report_error("unexpected launcher argument");
            return 125;
        }
    }
    if (config_fd < 0) {
        if (status_fd >= 0) {
            weft_exec_proto_status_t st = {-1, EPROTO};
            ssize_t ignored = write(status_fd, &st, sizeof(st));
            (void)ignored;
            close(status_fd);
        }
        report_error("missing --weft-exec-config-fd");
        return 125;
    }
    weft_exec_buf_t buf = {0};
    int rd = read_all_fd(config_fd, &buf);
    close(config_fd);
    if (rd != 0) {
        if (status_fd >= 0) {
            weft_exec_proto_status_t st = {-1, rd == -2 ? E2BIG : EIO};
            ssize_t ignored = write(status_fd, &st, sizeof(st));
            (void)ignored;
            close(status_fd);
        }
        report_error(rd == -2 ? "config exceeds protocol limit"
                             : "cannot read config");
        free(buf.data);
        return 125;
    }
    weft_exec_decoded_t dec;
    memset(&dec, 0, sizeof(dec));
    int err = 0;
    uint32_t stack_size = 0;
    uint32_t host_pid = 0;
    int flags = decode_config(buf.data, buf.len, &dec, &err, &stack_size,
                              &host_pid);
    free(buf.data);
    if (err != 0 && flags < 0) {
        decoded_free(&dec);
        if (status_fd >= 0) {
            weft_exec_proto_status_t st = {-1, err};
            ssize_t ignored = write(status_fd, &st, sizeof(st));
            (void)ignored;
            close(status_fd);
        }
        if (err == ENOMEM)
            report_error("out of memory decoding config");
        else
            report_error(err == EPROTO ? "invalid or truncated config"
                                       : "cannot read config");
        return 125;
    }

    weft_engine_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.struct_size = sizeof(cfg);
    cfg.abi_version = WEFT_ABI_VERSION;
    cfg.library_paths = dec.libpaths[0] ? dec.libpaths : NULL;
    cfg.dynarec = (flags & WEFT_EXEC_FLAG_DYNAREC) ? 1 : 0;
    cfg.trace = (flags & WEFT_EXEC_FLAG_TRACE) ? 1 : 0;
    cfg.exit_policy = WEFT_EXIT_LINUX;
    cfg.host_dispatch_signal = (flags & WEFT_EXEC_FLAG_HOST_DISPATCH) ? 1 : 0;
    cfg.guest_stack_size = stack_size;
    cfg.host_pid = host_pid;

    uint32_t g_argc = 0;
    while (dec.argv[g_argc])
        ++g_argc;
    const char** box_argv = (const char**)calloc((size_t)g_argc + 2,
                                                 sizeof(char*));
    if (!box_argv) {
        decoded_free(&dec);
        if (status_fd >= 0) {
            weft_exec_proto_status_t st = {-1, ENOMEM};
            ssize_t ignored = write(status_fd, &st, sizeof(st));
            (void)ignored;
            close(status_fd);
        }
        report_error("out of memory");
        return 125;
    }
    box_argv[0] = argv[0];
    box_argv[1] = dec.target;
    for (uint32_t i = 1; i < g_argc; ++i)
        box_argv[i + 1] = dec.argv[i];
    int box_argc = (int)g_argc + 1;

    /* Capture the real kernel auxv before switching to the guest envp. */
    char** real_env = environ;
    while (real_env && *real_env)
        ++real_env;
    const void* auxv = real_env ? (const void*)(real_env + 1) : NULL;

    /* Bind this helper to the embedded host process lifetime. This is a
     * generic host-process watchdog, independent of guest code and signals. */
    if (start_host_watchdog(host_pid) != 0) {
        if (status_fd >= 0) {
            weft_exec_proto_status_t st = {-1, ENOMEM};
            ssize_t ignored = write(status_fd, &st, sizeof(st));
            (void)ignored;
            close(status_fd);
        }
        free(box_argv);
        decoded_free(&dec);
        report_error("cannot start host lifetime watchdog");
        return 125;
    }

    /* The helper is dedicated to this guest; expose exactly the caller envp. */
    environ = dec.envp;
    int rc = weft_engine_exec_main(&cfg, dec.argv[0][0] ? dec.argv[0] : dec.target,
                                   box_argc, box_argv, dec.envp, status_fd,
                                   auxv);
    const char* errmsg = weft_engine_dlerror(NULL);
    if (rc < 0) {
        report_error(errmsg && errmsg[0] ? errmsg : "guest execution failed");
        int code = 126;
        if (errmsg && (strstr(errmsg, "not found") ||
                       strstr(errmsg, "No such file") ||
                       strstr(errmsg, "ENOENT")))
            code = 127;
        else if (rc == WEFT_ERR_BUSY || rc == WEFT_ERR_INVALID)
            code = (rc == WEFT_ERR_BUSY) ? 125 : 126;
        free(box_argv);
        decoded_free(&dec);
        return code;
    }
    free(box_argv);
    decoded_free(&dec);
    return rc;
}
