#include "log.h"
#include "server.h"
#include "worker.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <netdb.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <sys/sysctl.h>

#define STOP_GRACE_SEC 10.0

config_t g_cfg;
volatile sig_atomic_t g_stop = 0;
volatile sig_atomic_t g_reopen = 0;
static volatile sig_atomic_t g_child = 0;

typedef struct {
    pid_t pid;
    double started;
    double respawn_at;
} child_t;

static child_t *children;

static void on_signal(int sig)
{
    if (sig == SIGUSR1)
        return;  
    if (sig == SIGHUP)
        g_reopen = 1;
    else if (sig == SIGCHLD)
        g_child = 1;
    else
        g_stop = 1;
}

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  -a ADDR     listen address (default 0.0.0.0)\n"
            "  -p PORT     listen port (default 8080)\n"
            "  -r DIR      document root (default ./www)\n"
            "  -w N        worker processes (default: number of CPUs)\n"
            "  -c N        max simultaneous connections, all workers (default 10000)\n"
            "  -T SEC      idle/io timeout in seconds (default 30)\n"
            "  -l FILE     log file (default ./server.log)\n"
            "  -v LEVEL    log level: debug|info|warn|error (default info)\n"
            "  -u USER     drop privileges to USER when started as root\n"
            "  -f          duplicate log to stderr\n"
            "  -h          show this help\n",
            prog);
}

static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static int raise_fd_limit(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) < 0)
        return 1024;
    rlim_t want = rl.rlim_max;
    int per_proc = 0;
    size_t sz = sizeof per_proc;
    if (sysctlbyname("kern.maxfilesperproc", &per_proc, &sz, NULL, 0) == 0 && per_proc > 0 &&
        (rlim_t)per_proc < want)
        want = (rlim_t)per_proc;
    if (want == RLIM_INFINITY || want > 1048576)
        want = 1048576;
    if (want > rl.rlim_cur) {
        rl.rlim_cur = want;
        if (setrlimit(RLIMIT_NOFILE, &rl) < 0)
            getrlimit(RLIMIT_NOFILE, &rl);
    }
    if (rl.rlim_cur < want)
        want = rl.rlim_cur;
    return (int)want;
}

static int open_listener(void)
{
    struct addrinfo hints;
    struct addrinfo *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    int rc = getaddrinfo(g_cfg.host[0] ? g_cfg.host : NULL, g_cfg.port, &hints, &res);
    if (rc != 0) {
        log_msg(LOG_ERROR, "getaddrinfo(%s:%s): %s", g_cfg.host, g_cfg.port, gai_strerror(rc));
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(fd, 4096) == 0)
            break;
        log_msg(LOG_ERROR, "bind/listen %s:%s: %s", g_cfg.host, g_cfg.port, strerror(errno));
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd >= 0)
        set_nonblock(fd);
    return fd;
}

static int drop_privileges(void)
{
    if (!g_cfg.user[0]) {
        if (getuid() == 0)
            log_msg(LOG_WARN, "running as root, consider using -u USER");
        return 0;
    }
    if (getuid() != 0) {
        log_msg(LOG_WARN, "-u %s ignored: server is not started as root", g_cfg.user);
        return 0;
    }
    struct passwd *pw = getpwnam(g_cfg.user);
    if (!pw) {
        log_msg(LOG_ERROR, "unknown user %s", g_cfg.user);
        return -1;
    }
    gid_t gid = pw->pw_gid;
    if (setgroups(1, &gid) < 0 || setgid(pw->pw_gid) < 0 || setuid(pw->pw_uid) < 0) {
        log_msg(LOG_ERROR, "drop privileges: %s", strerror(errno));
        return -1;
    }
    if (setuid(0) == 0) {
        log_msg(LOG_ERROR, "privileges were not dropped");
        return -1;
    }
    log_msg(LOG_INFO, "privileges dropped to %s (uid=%d gid=%d)", g_cfg.user, (int)pw->pw_uid,
            (int)pw->pw_gid);
    return 0;
}

static void spawn_worker(int id, int lfd, const sigset_t *waitmask)
{
    pid_t pid = fork();
    if (pid < 0) {
        log_msg(LOG_ERROR, "fork worker %d: %s", id, strerror(errno));
        children[id].respawn_at = now_sec() + 1.0;
        return;
    }
    if (pid == 0) {
        signal(SIGCHLD, SIG_DFL);
        free(children);
        int rc = worker_run(id, lfd, waitmask);
        close(lfd);
        log_close();
        _exit(rc);
    }
    children[id].pid = pid;
    children[id].started = now_sec();
    shared_set_pid(id, pid);
    log_msg(LOG_DEBUG, "worker %d forked, pid=%d", id, (int)pid);
}

static int reap_children(void)
{
    int status;
    pid_t pid;
    double now = now_sec();
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (int i = 0; i < g_cfg.workers; i++) {
            if (children[i].pid != pid)
                continue;
            if (WIFSIGNALED(status))
                log_msg(g_stop ? LOG_INFO : LOG_WARN, "worker %d (pid=%d) killed by signal %d", i,
                        (int)pid, WTERMSIG(status));
            else if (WEXITSTATUS(status) != 0)
                log_msg(LOG_WARN, "worker %d (pid=%d) exited with code %d", i, (int)pid,
                        WEXITSTATUS(status));
            else
                log_msg(LOG_DEBUG, "worker %d (pid=%d) exited", i, (int)pid);
            children[i].pid = 0;
            shared_reset(i);
            if (!g_stop && shared_owner() == i)
                shared_pass_owner(i);
            children[i].respawn_at = now - children[i].started < 1.0 ? now + 1.0 : now;
            break;
        }
    }
    int alive = 0;
    for (int i = 0; i < g_cfg.workers; i++)
        if (children[i].pid > 0)
            alive++;
    return alive;
}

static void signal_children(int sig)
{
    for (int i = 0; i < g_cfg.workers; i++)
        if (children[i].pid > 0)
            kill(children[i].pid, sig);
}

static void master_loop(int lfd, const sigset_t *waitmask)
{
    while (!g_stop) {
        if (g_reopen) {
            g_reopen = 0;
            log_reopen();
            log_msg(LOG_INFO, "log file reopened");
            signal_children(SIGHUP);
        }
        if (g_child) {
            g_child = 0;
            reap_children();
        }

        double now = now_sec();
        double wait = -1;
        for (int i = 0; i < g_cfg.workers; i++) {
            if (children[i].pid > 0)
                continue;
            if (now >= children[i].respawn_at) {
                int first = children[i].started == 0;
                spawn_worker(i, lfd, waitmask);
                if (!first && children[i].pid > 0)
                    log_msg(LOG_WARN, "worker %d respawned, pid=%d", i, (int)children[i].pid);
            }
            if (children[i].pid <= 0) {
                double left = children[i].respawn_at - now;
                if (wait < 0 || left < wait)
                    wait = left > 0 ? left : 0;
            }
        }

        struct timespec ts;
        struct timespec *tp = NULL;
        if (wait >= 0) {
            ts.tv_sec = (time_t)wait;
            ts.tv_nsec = (long)((wait - (double)ts.tv_sec) * 1e9);
            tp = &ts;
        }
        if (pselect(0, NULL, NULL, NULL, tp, waitmask) < 0 && errno != EINTR) {
            log_msg(LOG_ERROR, "pselect: %s", strerror(errno));
            break;
        }
    }
}

static void stop_children(const sigset_t *waitmask)
{
    signal_children(SIGTERM);
    double deadline = now_sec() + STOP_GRACE_SEC;
    int killed = 0;
    while (reap_children() > 0) {
        if (!killed && now_sec() > deadline) {
            log_msg(LOG_WARN, "workers did not stop in %.0f s, SIGKILL", STOP_GRACE_SEC);
            signal_children(SIGKILL);
            killed = 1;
        }
        struct timespec ts = { 0, 100 * 1000 * 1000 };
        pselect(0, NULL, NULL, NULL, &ts, waitmask);
    }
}

int main(int argc, char **argv)
{
    char root_arg[PATH_MAX] = "./www";
    snprintf(g_cfg.host, sizeof g_cfg.host, "0.0.0.0");
    snprintf(g_cfg.port, sizeof g_cfg.port, "8080");
    snprintf(g_cfg.log_path, sizeof g_cfg.log_path, "./server.log");
    g_cfg.workers = 0;
    g_cfg.max_conn = 10000;
    g_cfg.timeout_sec = 30;
    g_cfg.log_level = LOG_INFO;

    int opt;
    while ((opt = getopt(argc, argv, "a:p:r:w:c:T:l:v:u:fh")) != -1) {
        switch (opt) {
        case 'a':
            snprintf(g_cfg.host, sizeof g_cfg.host, "%s", optarg);
            break;
        case 'p':
            snprintf(g_cfg.port, sizeof g_cfg.port, "%s", optarg);
            break;
        case 'r':
            snprintf(root_arg, sizeof root_arg, "%s", optarg);
            break;
        case 'w':
            g_cfg.workers = atoi(optarg);
            break;
        case 'c':
            g_cfg.max_conn = atoi(optarg);
            break;
        case 'T':
            g_cfg.timeout_sec = atoi(optarg);
            break;
        case 'l':
            snprintf(g_cfg.log_path, sizeof g_cfg.log_path, "%s", optarg);
            break;
        case 'v':
            g_cfg.log_level = log_level_parse(optarg);
            if (g_cfg.log_level < 0) {
                usage(argv[0]);
                return 2;
            }
            break;
        case 'u':
            snprintf(g_cfg.user, sizeof g_cfg.user, "%s", optarg);
            break;
        case 'f':
            g_cfg.log_stderr = 1;
            break;
        default:
            usage(argv[0]);
            return opt == 'h' ? 0 : 2;
        }
    }

    if (!realpath(root_arg, g_cfg.root)) {
        fprintf(stderr, "document root %s: %s\n", root_arg, strerror(errno));
        return 1;
    }
    struct stat st;
    if (stat(g_cfg.root, &st) < 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "document root %s is not a directory\n", g_cfg.root);
        return 1;
    }
    g_cfg.root_len = strlen(g_cfg.root);

    if (g_cfg.workers <= 0) {
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        g_cfg.workers = ncpu > 0 ? (int)ncpu : 4;
    }
    if (g_cfg.timeout_sec <= 0)
        g_cfg.timeout_sec = 30;
    if (g_cfg.max_conn <= 0)
        g_cfg.max_conn = 10000;
    g_cfg.max_fds = raise_fd_limit();

    if (log_open(g_cfg.log_path, g_cfg.log_level, g_cfg.log_stderr) < 0) {
        fprintf(stderr, "log file %s: %s\n", g_cfg.log_path, strerror(errno));
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGCHLD, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    sigset_t block;
    sigset_t waitmask;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGCHLD);
    sigaddset(&block, SIGUSR1);
    sigprocmask(SIG_BLOCK, &block, &waitmask);
    sigdelset(&waitmask, SIGINT);
    sigdelset(&waitmask, SIGTERM);
    sigdelset(&waitmask, SIGHUP);
    sigdelset(&waitmask, SIGCHLD);
    sigdelset(&waitmask, SIGUSR1);

    int lfd = open_listener();
    if (lfd < 0) {
        log_close();
        return 1;
    }
    if (drop_privileges() < 0 || shared_init(g_cfg.workers) < 0 ||
        !(children = calloc((size_t)g_cfg.workers, sizeof *children))) {
        log_msg(LOG_ERROR, "startup failed: %s", strerror(errno));
        close(lfd);
        log_close();
        return 1;
    }

    log_msg(LOG_INFO,
            SERVER_NAME " " SERVER_VERSION " started: http://%s:%s root=%s workers=%d "
            "max_conn=%d max_fds=%d timeout=%ds master pid=%d",
            g_cfg.host, g_cfg.port, g_cfg.root, g_cfg.workers, g_cfg.max_conn, g_cfg.max_fds,
            g_cfg.timeout_sec, (int)getpid());
    if (!g_cfg.log_stderr)
        fprintf(stderr,
                SERVER_NAME " listening on http://%s:%s, root %s, %d worker processes, log %s\n",
                g_cfg.host, g_cfg.port, g_cfg.root, g_cfg.workers, g_cfg.log_path);

    master_loop(lfd, &waitmask);

    log_msg(LOG_INFO, "shutdown requested, active connections=%d", shared_total());
    close(lfd);
    stop_children(&waitmask);
    free(children);
    log_msg(LOG_INFO, "server stopped");
    log_close();
    return 0;
}
