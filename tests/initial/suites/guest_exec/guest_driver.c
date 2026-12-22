#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char** environ;

int gexec_exec_fail(const char* path, const char* arg0)
{
    char* argv[] = {(char*)(arg0 ? arg0 : path), NULL};
    execve(path, argv, environ);
    return errno;
}

int gexec_exec_env(const char* path, const char* arg0, const char* arg1,
                   const char* env1)
{
    char* argv[] = {(char*)arg0, (char*)arg1, NULL};
    char* envp[] = {(char*)env1, NULL};
    execve(path, argv, envp);
    return errno;
}

int gexec_exec_path(const char* file, const char* path_env, const char* arg0)
{
    char pathbuf[4096];
    snprintf(pathbuf, sizeof(pathbuf), "PATH=%s", path_env ? path_env : "");
    char* argv[] = {(char*)arg0, NULL};
    char* envp[] = {pathbuf, NULL};
    execvpe(file, argv, envp);
    return errno;
}

int gexec_spawn(const char* path, const char* arg0, const char* arg1,
                const char* env1, int* out_pid)
{
    if (out_pid)
        *out_pid = -1;
    char* argv[] = {(char*)arg0, (char*)arg1, NULL};
    char* envp[] = {(char*)env1, NULL};
    pid_t pid = -1;
    int rc = posix_spawn(&pid, path, NULL, NULL, argv, envp);
    if (out_pid)
        *out_pid = (int)pid;
    return rc;
}

int gexec_proc_self(void)
{
    char* argv[] = {"proc_self", NULL};
    execve("/proc/self/exe", argv, environ);
    return errno;
}

int gexec_exec_argv3(const char* path, const char* arg0, const char* arg1,
                     const char* arg2, const char* env1)
{
    char* argv[] = {(char*)arg0, (char*)arg1, (char*)arg2, NULL};
    char* envp[] = {(char*)env1, NULL};
    execve(path, argv, envp);
    return errno;
}

int gexec_exec_null_env(const char* path, const char* arg0)
{
    char* argv[] = {(char*)arg0, NULL};
    execve(path, argv, NULL);
    return errno;
}

int gexec_exec_ebig(const char* path)
{
    size_t n = 70000;
    char** argv = (char**)calloc(n + 1, sizeof(char*));
    if (!argv)
        return ENOMEM;
    for (size_t i = 0; i < n; ++i) {
        argv[i] = "x";
    }
    char* envp[] = {"FOO=bar", NULL};
    execve(path, argv, envp);
    int e = errno;
    free(argv);
    return e;
}

int gexec_fd_cloexec_test(const char* path)
{
    int keep = open("/dev/null", O_RDONLY);
    if (keep < 0)
        return errno;
    int closefd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (closefd < 0) {
        int e = errno;
        close(keep);
        return e;
    }
    char keep_arg[32], close_arg[32];
    snprintf(keep_arg, sizeof(keep_arg), "fd=%d", keep);
    snprintf(close_arg, sizeof(close_arg), "fd=%d", closefd);
    char* argv[] = {(char*)"fdprobe", keep_arg, close_arg, NULL};
    char* envp[] = {(char*)"FOO=bar", NULL};
    execve(path, argv, envp);
    int e = errno;
    close(keep);
    close(closefd);
    return e;
}
