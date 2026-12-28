#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

int32_t so_start(const uint8_t *words, size_t n, int32_t *fd) {
    char *argv[64];
    int argc = 0;
    if (!n || words[n - 1]) return -1;
    for (size_t i = 0; i < n && argc < 63; i += strlen((const char *)words + i) + 1) argv[argc++] = (char *)words + i;
    argv[argc] = NULL;
    struct termios raw = {0};
    cfmakeraw(&raw);
    cfsetspeed(&raw, B9600);
    long most = sysconf(_SC_OPEN_MAX);
    if (most < 0 || most > 4096) most = 4096;
    int master;
    pid_t pid = forkpty(&master, NULL, &raw, NULL);
    if (pid < 0) return -1;
    if (pid == 0) {
        for (int i = 3; i < most; i++) close(i);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        umask(077);
        execv(argv[0], argv);
        _exit(127);
    }
    fcntl(master, F_SETFD, FD_CLOEXEC);
    fcntl(master, F_SETFL, O_NONBLOCK);
    *fd = master;
    return pid;
}

size_t so_read(int32_t fd, uint8_t *out, size_t cap) {
    ssize_t n = read(fd, out, cap);
    return n > 0 ? (size_t)n : 0;
}

int32_t so_write(int32_t fd, const uint8_t *p, size_t n) { return write(fd, p, n) == (ssize_t)n; }
void so_close(int32_t fd) { close(fd); }

int32_t so_ended(int32_t pid) {
    int s;
    pid_t r = waitpid(pid, &s, WNOHANG);
    if (r == 0 || (r < 0 && errno == EINTR)) return -1;
    if (r < 0) return 255;
    return WIFEXITED(s) ? WEXITSTATUS(s) : 256 + WTERMSIG(s);
}

void so_kill(int32_t pid, int32_t sig) { if (pid > 1) kill(pid, sig); }

int32_t so_runs(int32_t pid, const uint8_t *path, size_t n) {
    if (pid <= 1) return 0;
    char proc[64], at[PATH_MAX];
    snprintf(proc, sizeof proc, "/proc/%d/exe", pid);
    ssize_t k = readlink(proc, at, sizeof at - 1);
    return k > 0 && (size_t)k == n && memcmp(at, path, n) == 0;
}
