#include "worker.h"
#include "fdset.h"
#include "http.h"
#include "log.h"
#include "server.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define SENDFILE_CHUNK (256 * 1024)
#define ACCEPT_BATCH 256
#define BALANCE_SLACK 16

#define SEND_FLAGS 0

enum { CS_READ, CS_WRITE };

typedef struct {
    atomic_int load;
    atomic_int pid;
} wslot_t;

typedef struct {
    atomic_int total;
    atomic_int owner;
    wslot_t w[];
} shared_t;

typedef struct {
    int fd;
    int state;
    int keep_alive;
    unsigned requests;
    const char *reason;
    char peer[64];
    size_t in_len;
    size_t out_len;
    size_t out_off;
    int file_fd;
    off_t file_off;
    off_t file_end;
    off_t sent;
    double last;
    double req_start;
    http_req_t req;
    char in[HTTP_REQ_MAX];
    char out[HTTP_OUT_MAX];
} conn_t;

typedef struct {
    int id;
    int lfd;
    int spare;
    pid_t ppid;
    conn_t **conns;
    size_t nconn;
    size_t cap;
    size_t max_local;
    fdset_t rset;
    fdset_t wset;
    char *scratch;
    long long requests;
    long long bytes;
    long long accepted;
    long long rejected;
} worker_t;

static shared_t *shm;
static int shm_n;

int shared_init(int nworkers)
{
    size_t size = sizeof(shared_t) + (size_t)nworkers * sizeof(wslot_t);
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (p == MAP_FAILED)
        return -1;
    shm = p;
    shm_n = nworkers;
    atomic_init(&shm->total, 0);
    atomic_init(&shm->owner, 0);
    for (int i = 0; i < nworkers; i++) {
        atomic_init(&shm->w[i].load, 0);
        atomic_init(&shm->w[i].pid, 0);
    }
    return 0;
}

void shared_set_pid(int id, pid_t pid)
{
    atomic_store(&shm->w[id].pid, (int)pid);
}

void shared_pass_owner(int except)
{
    int best = -1;
    int best_load = 0;
    for (int i = 0; i < shm_n; i++) {
        if (i == except || atomic_load(&shm->w[i].pid) <= 0)
            continue;
        int l = atomic_load(&shm->w[i].load);
        if (best < 0 || l < best_load) {
            best = i;
            best_load = l;
        }
    }
    if (best < 0)
        return;
    atomic_store(&shm->owner, best);
    kill((pid_t)atomic_load(&shm->w[best].pid), SIGUSR1);
}

int shared_owner(void)
{
    return atomic_load(&shm->owner);
}

void shared_reset(int id)
{
    int l = atomic_exchange(&shm->w[id].load, 0);
    atomic_fetch_sub(&shm->total, l);
    atomic_store(&shm->w[id].pid, 0);
}

int shared_load(int id)
{
    return atomic_load(&shm->w[id].load);
}

int shared_total(void)
{
    return atomic_load(&shm->total);
}

static void load_add(int id, int d)
{
    atomic_fetch_add(&shm->w[id].load, d);
    atomic_fetch_add(&shm->total, d);
}

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void format_peer(const struct sockaddr_storage *addr, socklen_t len, char *out, size_t cap)
{
    char host[NI_MAXHOST] = "?";
    char serv[NI_MAXSERV] = "?";
    getnameinfo((const struct sockaddr *)addr, len, host, sizeof host, serv, sizeof serv,
                NI_NUMERICHOST | NI_NUMERICSERV);
    snprintf(out, cap, "%s:%s", host, serv);
}

static ssize_t send_file(int sock, int fd, off_t off, size_t count, char *buf)
{
    ssize_t n = pread(fd, buf, count, off);
    if (n <= 0)
        return n;
    return send(sock, buf, (size_t)n, SEND_FLAGS);
}

static void log_access(conn_t *c, const char *note)
{
    if (!log_enabled(LOG_INFO))
        return;
    double ms = (now_sec() - c->req_start) * 1000.0;
    log_msg(LOG_INFO, "%s \"%s %s %s\" %d %lld %.3fms%s%s", c->peer, c->req.method, c->req.target,
            c->req.version, c->req.status, (long long)c->sent, ms, note ? " " : "", note ? note : "");
}

static void conn_close(worker_t *w, conn_t *c)
{
    if (c->state == CS_WRITE)
        log_access(c, "aborted");
    if (c->file_fd >= 0)
        close(c->file_fd);
    log_msg(LOG_DEBUG, "close %s fd=%d requests=%u reason=%s", c->peer, c->fd, c->requests,
            c->reason ? c->reason : "-");
    close(c->fd);
    free(c);
    load_add(w->id, -1);
}

static void conn_add(worker_t *w, int fd, const struct sockaddr_storage *addr, socklen_t len)
{
    conn_t *c = NULL;
    if (w->nconn == w->cap) {
        size_t ncap = w->cap ? w->cap * 2 : 64;
        conn_t **nc = realloc(w->conns, ncap * sizeof *nc);
        if (!nc)
            goto fail;
        w->conns = nc;
        w->cap = ncap;
    }
    c = malloc(sizeof *c);
    if (!c)
        goto fail;

    c->fd = fd;
    c->state = CS_READ;
    c->keep_alive = 1;
    c->requests = 0;
    c->reason = NULL;
    c->in_len = 0;
    c->out_len = 0;
    c->out_off = 0;
    c->file_fd = -1;
    c->file_off = 0;
    c->file_end = 0;
    c->sent = 0;
    c->last = now_sec();
    c->req_start = c->last;
    http_req_reset(&c->req);
    format_peer(addr, len, c->peer, sizeof c->peer);

    w->conns[w->nconn++] = c;
    w->accepted++;
    load_add(w->id, 1);
    log_msg(LOG_DEBUG, "accept %s fd=%d load=%zu", c->peer, c->fd, w->nconn);
    return;

fail:
    log_msg(LOG_ERROR, "out of memory, dropping connection fd=%d", fd);
    close(fd);
}

static void reject_busy(int fd)
{
    char out[HTTP_OUT_MAX];
    http_req_t r;
    http_req_reset(&r);
    size_t n = http_error(503, &r, out, sizeof out);
    set_nonblock(fd);
    if (send(fd, out, n, SEND_FLAGS) < 0)
        log_msg(LOG_DEBUG, "send 503: %s", strerror(errno));
    close(fd);
}

static void setup_client(int fd)
{
    int one = 1;
    set_nonblock(fd);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
}

static int accept_budget(const worker_t *w)
{
    if (w->nconn >= w->max_local)
        return 0;
    int mine = shared_load(w->id);
    int min = mine;
    for (int i = 0; i < shm_n; i++) {
        if (atomic_load(&shm->w[i].pid) <= 0)
            continue;
        int l = shared_load(i);
        if (l < min)
            min = l;
    }
    int slack = shared_total() / shm_n / 8;
    if (slack < BALANCE_SLACK)
        slack = BALANCE_SLACK;
    int headroom = slack - (mine - min);
    if (headroom < 0)
        return 0;
    int batch = headroom < ACCEPT_BATCH ? headroom + 1 : ACCEPT_BATCH;
    size_t slots = w->max_local - w->nconn;
    return slots < (size_t)batch ? (int)slots : batch;
}

static void accept_batch(worker_t *w, int budget)
{
    for (int i = 0; i < budget; i++) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof ss;
        int fd = accept(w->lfd, (struct sockaddr *)&ss, &sl);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return;
            if ((errno == EMFILE || errno == ENFILE) && w->spare >= 0) {
                log_msg(LOG_WARN, "accept: %s, dropping connection", strerror(errno));
                close(w->spare);
                fd = accept(w->lfd, NULL, NULL);
                if (fd >= 0)
                    close(fd);
                w->spare = open("/dev/null", O_RDONLY);
                continue;
            }
            log_msg(LOG_ERROR, "accept: %s", strerror(errno));
            return;
        }

        if (fd >= g_cfg.max_fds) {
            log_msg(LOG_WARN, "fd %d exceeds fd set size %d", fd, g_cfg.max_fds);
            close(fd);
            continue;
        }
        if (shared_total() >= g_cfg.max_conn) {
            log_msg(LOG_WARN, "connection limit %d reached, 503", g_cfg.max_conn);
            reject_busy(fd);
            w->rejected++;
            continue;
        }

        setup_client(fd);
        conn_add(w, fd, &ss, sl);
    }
}

static void begin_write(conn_t *c)
{
    c->out_off = 0;
    c->sent = 0;
    c->file_fd = c->req.fd;
    c->file_off = c->req.off;
    c->file_end = c->req.end;
    c->keep_alive = c->req.keep_alive;
    c->state = CS_WRITE;
}

static int do_write(worker_t *w, conn_t *c)
{
    if (c->out_off < c->out_len) {
        ssize_t n = send(c->fd, c->out + c->out_off, c->out_len - c->out_off, SEND_FLAGS);
        if (n > 0) {
            c->out_off += (size_t)n;
            c->sent += n;
            c->last = now_sec();
            return c->out_off == c->out_len &&
                   (c->file_fd < 0 || c->file_off == c->file_end);
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        return -1;
    }

    if (c->file_fd >= 0 && c->file_off < c->file_end) {
        size_t chunk = (size_t)(c->file_end - c->file_off);
        if (chunk > SENDFILE_CHUNK)
            chunk = SENDFILE_CHUNK;
        ssize_t n = send_file(c->fd, c->file_fd, c->file_off, chunk, w->scratch);
        if (n > 0) {
            c->file_off += n;
            c->sent += n;
            c->last = now_sec();
            return c->file_off == c->file_end;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        return -1;
    }
    return 1;
}

static void finish_request(worker_t *w, conn_t *c)
{
    if (c->file_fd >= 0) {
        close(c->file_fd);
        c->file_fd = -1;
    }
    c->requests++;
    w->requests++;
    w->bytes += c->sent;
    log_access(c, NULL);
    c->state = CS_READ;
}

static int drive(worker_t *w, conn_t *c)
{
    int wrote = 0;
    for (;;) {
        if (c->state == CS_READ) {
            if (c->in_len == 0)
                return 1;
            ssize_t hl = http_find_end(c->in, c->in_len);
            c->req_start = now_sec();
            if (hl < 0) {
                if (c->in_len < sizeof c->in)
                    return 1;
                http_req_reset(&c->req);
                c->out_len = http_error(431, &c->req, c->out, sizeof c->out);
                c->in_len = 0;
            } else {
                c->out_len = http_process(c->in, (size_t)hl, &c->req, c->out, sizeof c->out);
                memmove(c->in, c->in + hl, c->in_len - (size_t)hl);
                c->in_len -= (size_t)hl;
            }
            begin_write(c);
        }

        if (wrote)
            return 1;
        int r = do_write(w, c);
        wrote = 1;
        if (r < 0) {
            c->reason = "write error";
            return 0;
        }
        if (r == 0)
            return 1;

        finish_request(w, c);
        if (!c->keep_alive) {
            c->reason = "connection: close";
            return 0;
        }
    }
}

static int on_readable(worker_t *w, conn_t *c)
{
    if (c->in_len < sizeof c->in) {
        ssize_t n = recv(c->fd, c->in + c->in_len, sizeof c->in - c->in_len, 0);
        if (n == 0) {
            c->reason = "peer closed";
            return 0;
        }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                return 1;
            c->reason = "read error";
            return 0;
        }
        c->in_len += (size_t)n;
        c->last = now_sec();
    }
    return drive(w, c);
}

static void close_all(worker_t *w, const char *reason)
{
    for (size_t i = 0; i < w->nconn; i++) {
        w->conns[i]->reason = reason;
        conn_close(w, w->conns[i]);
    }
    w->nconn = 0;
}

static void worker_loop(worker_t *w, const sigset_t *waitmask)
{
    while (!g_stop) {
        if (g_reopen) {
            g_reopen = 0;
            log_reopen();
        }
        if (getppid() != w->ppid) {
            log_msg(LOG_WARN, "master process is gone, exiting");
            break;
        }

        int budget = 0;
        if (shared_owner() == w->id) {
            budget = accept_budget(w);
            if (budget == 0)
                shared_pass_owner(w->id);
        }
        int listening = budget > 0;
        int maxfd = listening ? w->lfd : -1;
        for (size_t i = 0; i < w->nconn; i++)
            if (w->conns[i]->fd > maxfd)
                maxfd = w->conns[i]->fd;

        fdset_clear(&w->rset, maxfd + 1);
        fdset_clear(&w->wset, maxfd + 1);
        if (listening)
            fdset_add(&w->rset, w->lfd);
        for (size_t i = 0; i < w->nconn; i++) {
            conn_t *c = w->conns[i];
            fdset_add(c->state == CS_READ ? &w->rset : &w->wset, c->fd);
        }

        struct timespec ts = { 1, 0 };
        int n = pselect(maxfd + 1, fdset_raw(&w->rset), fdset_raw(&w->wset), NULL, &ts, waitmask);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            log_msg(LOG_ERROR, "pselect: %s", strerror(errno));
            break;
        }

        if (n > 0 && listening && fdset_has(&w->rset, w->lfd)) {
            accept_batch(w, budget);
            if (accept_budget(w) == 0)
                shared_pass_owner(w->id);
        }

        double now = now_sec();
        for (size_t i = 0; i < w->nconn;) {
            conn_t *c = w->conns[i];
            int alive = 1;
            if (n > 0 && c->state == CS_READ && fdset_has(&w->rset, c->fd)) {
                alive = on_readable(w, c);
            } else if (n > 0 && c->state == CS_WRITE && fdset_has(&w->wset, c->fd)) {
                alive = drive(w, c);
            } else if (now - c->last > g_cfg.timeout_sec) {
                c->reason = "timeout";
                alive = 0;
            }
            if (alive) {
                i++;
            } else {
                conn_close(w, c);
                w->conns[i] = w->conns[--w->nconn];
            }
        }
    }
}

int worker_run(int id, int lfd, const sigset_t *waitmask)
{
    worker_t w;
    memset(&w, 0, sizeof w);
    w.id = id;
    w.lfd = lfd;
    w.ppid = getppid();
    shared_set_pid(id, getpid());
    w.max_local = g_cfg.max_fds > 128 ? (size_t)(g_cfg.max_fds - 64) / 2 : 32;

    char name[16];
    snprintf(name, sizeof name, "w%d", id);
    log_set_name(name);

    if (fdset_init(&w.rset, g_cfg.max_fds) < 0 || fdset_init(&w.wset, g_cfg.max_fds) < 0 ||
        !(w.scratch = malloc(SENDFILE_CHUNK))) {
        log_msg(LOG_ERROR, "worker init: out of memory");
        return 1;
    }
    w.spare = open("/dev/null", O_RDONLY);
    log_msg(LOG_INFO, "worker started, pid=%d", (int)getpid());

    worker_loop(&w, waitmask);
    close_all(&w, "shutdown");

    log_msg(LOG_INFO, "worker stopped: connections=%lld rejected=%lld requests=%lld bytes=%lld",
            w.accepted, w.rejected, w.requests, w.bytes);
    fdset_free(&w.rset);
    fdset_free(&w.wset);
    free(w.scratch);
    free(w.conns);
    if (w.spare >= 0)
        close(w.spare);
    return 0;
}
