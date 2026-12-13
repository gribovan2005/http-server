#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <sys/sysctl.h>

#define SEND_FLAGS 0

#define MIB (1024.0 * 1024.0)

enum { S_OFF, S_CONNECTING, S_SENDING, S_HDR, S_BODY };
enum { CONNECT_DEADLINE = -1 };

typedef struct {
    int fd;
    int state;
    int established;
    int connect_error;
    int close_after;
    int status;
    size_t req_off;
    size_t hdr_len;
    long long body_left;
    double t_start;
    double t_conn;
    long long bytes;
    long long reqs;
    long long errors;
    char hdr[4096];
} cconn_t;

typedef struct {
    int id;
    pthread_t tid;
    cconn_t *c;
    int n;
    uint32_t *lat;
    size_t nlat;
    size_t caplat;
    long long codes[6];
    long long reconnects;
    int established;
    struct pollfd *pfd;
    int *pidx;
    char *buf;
} cthread_t;

static struct {
    char host[256];
    char port[16];
    char path[1024];
    int conns;
    int threads;
    double duration;
    int keepalive;
    int head;
    int csv;
    int batch;
    int timeout;
    char per_conn_file[1024];
} opt;

static struct sockaddr_storage target;
static socklen_t target_len;
static char request[2048];
static size_t request_len;
static double t_run_start;
static double t_run_end;

static pthread_mutex_t bm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t bc = PTHREAD_COND_INITIALIZER;
static int bcount;
static int bgen;

#define BUF_SIZE (256 * 1024)

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void barrier_wait(int total)
{
    pthread_mutex_lock(&bm);
    int gen = bgen;
    if (++bcount == total) {
        bcount = 0;
        bgen++;
        t_run_start = now_sec();
        pthread_cond_broadcast(&bc);
    } else {
        while (gen == bgen)
            pthread_cond_wait(&bc, &bm);
    }
    pthread_mutex_unlock(&bm);
}

static void raise_fd_limit(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) < 0)
        return;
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
        setrlimit(RLIMIT_NOFILE, &rl);
    }
}

static void add_latency(cthread_t *t, double sec)
{
    if (t->nlat == t->caplat) {
        size_t ncap = t->caplat ? t->caplat * 2 : 4096;
        uint32_t *nl = realloc(t->lat, ncap * sizeof *nl);
        if (!nl)
            return;
        t->lat = nl;
        t->caplat = ncap;
    }
    double us = sec * 1e6;
    t->lat[t->nlat++] = us > 4e9 ? 4000000000u : (uint32_t)us;
}

static void conn_off(cconn_t *c)
{
    if (c->fd >= 0)
        close(c->fd);
    c->fd = -1;
    c->state = S_OFF;
}

static int start_connect(cconn_t *c)
{
    int fd = socket(target.ss_family, SOCK_STREAM, 0);
    if (fd < 0)
        return errno;
    int error;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0)
        goto failed;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    if (connect(fd, (struct sockaddr *)&target, target_len) < 0 && errno != EINPROGRESS)
        goto failed;
    c->fd = fd;
    c->state = S_CONNECTING;
    c->t_conn = now_sec();
    return 0;

failed:
    error = errno;
    close(fd);
    return error;
}

static int connect_done(cconn_t *c)
{
    int err = 0;
    socklen_t el = sizeof err;
    if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &el) < 0)
        return errno;
    return err;
}

static int do_send(cconn_t *c)
{
    while (c->req_off < request_len) {
        ssize_t n = send(c->fd, request + c->req_off, request_len - c->req_off, SEND_FLAGS);
        if (n > 0) {
            c->req_off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        return -1;
    }
    c->state = S_HDR;
    c->hdr_len = 0;
    return 1;
}

static int begin_request(cconn_t *c)
{
    c->state = S_SENDING;
    c->req_off = 0;
    c->t_start = now_sec();
    return do_send(c) < 0 ? -1 : 0;
}

static int complete(cthread_t *t, cconn_t *c)
{
    add_latency(t, now_sec() - c->t_start);
    c->reqs++;
    int cls = c->status / 100;
    t->codes[cls >= 1 && cls <= 5 ? cls : 0]++;
    if (!opt.keepalive || c->close_after) {
        conn_off(c);
        t->reconnects++;
        if (start_connect(c) != 0) {
            c->errors++;
            return -1;
        }
        return 0;
    }
    return begin_request(c);
}

static int on_read(cthread_t *t, cconn_t *c)
{
    if (c->state == S_HDR) {
        ssize_t n = recv(c->fd, c->hdr + c->hdr_len, sizeof c->hdr - c->hdr_len - 1, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            return 0;
        if (n <= 0)
            return -1;
        c->hdr_len += (size_t)n;
        c->bytes += n;
        c->hdr[c->hdr_len] = 0;
        char *end = strstr(c->hdr, "\r\n\r\n");
        if (!end)
            return c->hdr_len >= sizeof c->hdr - 1 ? -1 : 0;
        size_t hl = (size_t)(end + 4 - c->hdr);
        long long extra = (long long)(c->hdr_len - hl);
        end[2] = 0;
        c->status = 0;
        sscanf(c->hdr, "HTTP/%*d.%*d %d", &c->status);
        long long cl = 0;
        char *h = strcasestr(c->hdr, "\r\ncontent-length:");
        if (h)
            cl = strtoll(h + 17, NULL, 10);
        c->close_after = strcasestr(c->hdr, "\r\nconnection: close") != NULL;
        if (opt.head)
            cl = 0;
        c->body_left = cl - extra;
        if (c->body_left < 0)
            c->body_left = 0;
        c->state = S_BODY;
        if (c->body_left == 0)
            return complete(t, c);
        return 0;
    }

    size_t want = c->body_left < BUF_SIZE ? (size_t)c->body_left : BUF_SIZE;
    ssize_t n = recv(c->fd, t->buf, want, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return 0;
    if (n <= 0)
        return -1;
    c->bytes += n;
    c->body_left -= n;
    if (c->body_left == 0)
        return complete(t, c);
    return 0;
}

static void ramp_up(cthread_t *t)
{
    int next = 0;
    int inflight = 0;

    while (next < t->n || inflight > 0) {
        while (next < t->n && inflight < opt.batch) {
            int i = next++;
            cconn_t *c = &t->c[i];
            c->connect_error = start_connect(c);
            if (c->connect_error)
                continue;
            t->pfd[inflight] = (struct pollfd){ .fd = c->fd, .events = POLLOUT };
            t->pidx[inflight++] = i;
        }
        if (inflight == 0)
            break;
        int r = poll(t->pfd, (nfds_t)inflight, 100);
        if (r < 0 && errno == EINTR)
            continue;
        int poll_error = r < 0 ? errno : 0;
        double now = now_sec();
        int remaining = 0;
        for (int k = 0; k < inflight; k++) {
            cconn_t *c = &t->c[t->pidx[k]];
            if (poll_error)
                c->connect_error = poll_error;
            else if (r > 0 && t->pfd[k].revents)
                c->connect_error = connect_done(c);
            else if (now - c->t_conn >= opt.timeout)
                c->connect_error = CONNECT_DEADLINE;
            else {
                t->pfd[remaining] = t->pfd[k];
                t->pidx[remaining++] = t->pidx[k];
                continue;
            }

            if (c->connect_error) {
                conn_off(c);
            } else {
                c->state = S_OFF;
                c->established = 1;
                t->established++;
            }
        }
        inflight = remaining;
    }
}

static void *thread_main(void *arg)
{
    cthread_t *t = arg;
    ramp_up(t);
    barrier_wait(opt.threads);

    double deadline = t_run_start + opt.duration;
    for (int i = 0; i < t->n; i++) {
        cconn_t *c = &t->c[i];
        if (c->established && begin_request(c) < 0) {
            c->errors++;
            conn_off(c);
        }
    }

    for (;;) {
        double now = now_sec();
        if (now >= deadline)
            break;
        int np = 0;
        for (int i = 0; i < t->n; i++) {
            cconn_t *c = &t->c[i];
            if (c->state == S_OFF) {
                if (!c->established)
                    continue;
                t->reconnects++;
                if (start_connect(c) != 0) {
                    c->errors++;
                    continue;
                }
            }
            t->pfd[np].fd = c->fd;
            t->pfd[np].events = (c->state == S_CONNECTING || c->state == S_SENDING) ? POLLOUT : POLLIN;
            t->pidx[np++] = i;
        }
        if (np == 0) {
            usleep(10000);
            continue;
        }
        int ms = (int)((deadline - now) * 1000) + 1;
        if (ms > 100)
            ms = 100;
        int r = poll(t->pfd, (nfds_t)np, ms);
        if (r <= 0)
            continue;
        for (int k = 0; k < np; k++) {
            if (!t->pfd[k].revents)
                continue;
            cconn_t *c = &t->c[t->pidx[k]];
            int rc = 0;
            switch (c->state) {
            case S_CONNECTING:
                rc = connect_done(c) == 0 ? begin_request(c) : -1;
                break;
            case S_SENDING:
                rc = do_send(c) < 0 ? -1 : 0;
                break;
            case S_HDR:
            case S_BODY:
                rc = on_read(t, c);
                break;
            default:
                break;
            }
            if (rc < 0) {
                c->errors++;
                conn_off(c);
            }
        }
    }

    for (int i = 0; i < t->n; i++)
        conn_off(&t->c[i]);
    return NULL;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a;
    double y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  -H HOST     server host (default 127.0.0.1)\n"
            "  -p PORT     server port (default 8080)\n"
            "  -u PATH     request path (default /)\n"
            "  -c N        concurrent connections (default 10)\n"
            "  -t N        client threads (default 4)\n"
            "  -d SEC      test duration (default 10)\n"
            "  -b N        max connects in flight per thread during ramp-up (default 16)\n"
            "  -T SEC      connect timeout (default 10)\n"
            "  -K          disable keep-alive (new connection per request)\n"
            "  -I          use HEAD instead of GET\n"
            "  -C          print a CSV line instead of a report\n"
            "  -o FILE     write per-connection statistics as CSV\n",
            prog);
}

int main(int argc, char **argv)
{
    snprintf(opt.host, sizeof opt.host, "127.0.0.1");
    snprintf(opt.port, sizeof opt.port, "8080");
    snprintf(opt.path, sizeof opt.path, "/");
    opt.conns = 10;
    opt.threads = 4;
    opt.duration = 10;
    opt.keepalive = 1;
    opt.batch = 16;
    opt.timeout = 10;

    int o;
    while ((o = getopt(argc, argv, "H:p:u:c:t:d:b:T:KICo:h")) != -1) {
        switch (o) {
        case 'H':
            snprintf(opt.host, sizeof opt.host, "%s", optarg);
            break;
        case 'p':
            snprintf(opt.port, sizeof opt.port, "%s", optarg);
            break;
        case 'u':
            snprintf(opt.path, sizeof opt.path, "%s", optarg);
            break;
        case 'c':
            opt.conns = atoi(optarg);
            break;
        case 't':
            opt.threads = atoi(optarg);
            break;
        case 'd':
            opt.duration = atof(optarg);
            break;
        case 'b':
            opt.batch = atoi(optarg);
            break;
        case 'T':
            opt.timeout = atoi(optarg);
            break;
        case 'K':
            opt.keepalive = 0;
            break;
        case 'I':
            opt.head = 1;
            break;
        case 'C':
            opt.csv = 1;
            break;
        case 'o':
            snprintf(opt.per_conn_file, sizeof opt.per_conn_file, "%s", optarg);
            break;
        default:
            usage(argv[0]);
            return o == 'h' ? 0 : 2;
        }
    }
    if (opt.conns < 1 || opt.threads < 1 || opt.duration <= 0 || opt.batch < 1) {
        usage(argv[0]);
        return 2;
    }
    if (opt.threads > opt.conns)
        opt.threads = opt.conns;

    signal(SIGPIPE, SIG_IGN);
    raise_fd_limit();

    struct addrinfo hints;
    struct addrinfo *res;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo(opt.host, opt.port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(rc));
        return 1;
    }
    memcpy(&target, res->ai_addr, res->ai_addrlen);
    target_len = res->ai_addrlen;
    freeaddrinfo(res);

    request_len = (size_t)snprintf(request, sizeof request,
                                   "%s %s HTTP/1.1\r\nHost: %s:%s\r\nUser-Agent: bench/1.0\r\n%s\r\n",
                                   opt.head ? "HEAD" : "GET", opt.path, opt.host, opt.port,
                                   opt.keepalive ? "" : "Connection: close\r\n");

    cconn_t *all = calloc((size_t)opt.conns, sizeof *all);
    cthread_t *th = calloc((size_t)opt.threads, sizeof *th);
    if (!all || !th) {
        fprintf(stderr, "out of memory\n");
        return 1;
    }
    for (int i = 0; i < opt.conns; i++)
        all[i].fd = -1;

    int per = opt.conns / opt.threads;
    int rem = opt.conns % opt.threads;
    int off = 0;
    for (int i = 0; i < opt.threads; i++) {
        th[i].id = i;
        th[i].n = per + (i < rem);
        th[i].c = all + off;
        off += th[i].n;
        th[i].pfd = calloc((size_t)th[i].n, sizeof *th[i].pfd);
        th[i].pidx = calloc((size_t)th[i].n, sizeof *th[i].pidx);
        th[i].buf = malloc(BUF_SIZE);
        if (!th[i].pfd || !th[i].pidx || !th[i].buf) {
            fprintf(stderr, "out of memory\n");
            return 1;
        }
    }

    double ramp_start = now_sec();
    for (int i = 0; i < opt.threads; i++)
        pthread_create(&th[i].tid, NULL, thread_main, &th[i]);
    for (int i = 0; i < opt.threads; i++)
        pthread_join(th[i].tid, NULL);
    t_run_end = now_sec();
    double dur = t_run_end - t_run_start;
    if (dur > opt.duration + 0.5)
        dur = opt.duration;

    long long reqs = 0, bytes = 0, errors = 0, reconnects = 0;
    long long codes[6] = { 0 };
    int established = 0, failed = 0, served = 0;
    int connect_deadlines = 0;
    int connect_errors[ELAST + 1] = { 0 };
    size_t nlat = 0;
    for (int i = 0; i < opt.threads; i++) {
        established += th[i].established;
        reconnects += th[i].reconnects;
        nlat += th[i].nlat;
        for (int k = 0; k < 6; k++)
            codes[k] += th[i].codes[k];
    }

    double *rates = calloc((size_t)opt.conns, sizeof *rates);
    int nrates = 0;
    for (int i = 0; i < opt.conns; i++) {
        reqs += all[i].reqs;
        bytes += all[i].bytes;
        errors += all[i].errors;
        int error = all[i].connect_error;
        if (error) {
            failed++;
            if (error == CONNECT_DEADLINE)
                connect_deadlines++;
            else if (error > 0 && error <= ELAST)
                connect_errors[error]++;
            else
                connect_errors[0]++;
        }
        if (all[i].reqs > 0)
            served++;
        if (all[i].established)
            rates[nrates++] = (double)all[i].bytes / MIB / dur;
    }
    qsort(rates, (size_t)nrates, sizeof *rates, cmp_d);
    double rsum = 0;
    for (int i = 0; i < nrates; i++)
        rsum += rates[i];
    double rmin = nrates ? rates[0] : 0;
    double rmax = nrates ? rates[nrates - 1] : 0;
    double ravg = nrates ? rsum / nrates : 0;
    double rmed = nrates ? rates[nrates / 2] : 0;

    uint32_t *lat = malloc((nlat ? nlat : 1) * sizeof *lat);
    size_t p = 0;
    for (int i = 0; i < opt.threads; i++) {
        memcpy(lat + p, th[i].lat, th[i].nlat * sizeof *lat);
        p += th[i].nlat;
    }
    qsort(lat, nlat, sizeof *lat, cmp_u32);
    double lsum = 0;
    for (size_t i = 0; i < nlat; i++)
        lsum += lat[i];
    double lavg = nlat ? lsum / (double)nlat / 1000.0 : 0;
    double l50 = nlat ? lat[nlat / 2] / 1000.0 : 0;
    double l90 = nlat ? lat[(size_t)(nlat * 0.90)] / 1000.0 : 0;
    double l99 = nlat ? lat[(size_t)(nlat * 0.99)] / 1000.0 : 0;
    double lmax = nlat ? lat[nlat - 1] / 1000.0 : 0;
    double total_mb = (double)bytes / MIB;
    long long non2xx = codes[0] + codes[1] + codes[3] + codes[4] + codes[5];

    double ramp_duration = t_run_start - ramp_start;
    if (failed) {
        fprintf(stderr, "Ramp-up %.2f s, failed %d, timed out after %d s: %d\n",
                ramp_duration, failed, opt.timeout, connect_deadlines);
        for (int error = 1; error <= ELAST; error++)
            if (connect_errors[error])
                fprintf(stderr, "  errno %d (%s): %d\n", error, strerror(error), connect_errors[error]);
        if (connect_errors[0])
            fprintf(stderr, "  Unknown error: %d\n", connect_errors[0]);
    }

    if (opt.per_conn_file[0]) {
        FILE *f = fopen(opt.per_conn_file, "w");
        if (f) {
            fprintf(f, "conn,established,requests,errors,bytes,mib_per_s\n");
            for (int i = 0; i < opt.conns; i++)
                fprintf(f, "%d,%d,%lld,%lld,%lld,%.4f\n", i, all[i].established, all[i].reqs,
                        all[i].errors, all[i].bytes, (double)all[i].bytes / MIB / dur);
            fclose(f);
        }
    }

    if (opt.csv) {
        printf("%d,%d,%d,%d,%.2f,%lld,%.1f,%lld,%lld,%.2f,%.2f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n",
               opt.conns, established, failed, served, dur, reqs, reqs / dur, errors, non2xx, total_mb,
               total_mb / dur, rmin, ravg, rmed, rmax, lavg, l50, l99, lmax);
    } else {
        printf("Target:        http://%s:%s%s (%s, keep-alive %s)\n", opt.host, opt.port, opt.path,
               opt.head ? "HEAD" : "GET", opt.keepalive ? "on" : "off");
        printf("Connections:   requested %d, established %d, failed %d, served %d\n", opt.conns,
               established, failed, served);
        printf("Threads:       %d, ramp-up %.2f s, duration %.2f s, reconnects %lld\n",
               opt.threads, ramp_duration, dur, reconnects);
        printf("Requests:      %lld (%.1f req/s), errors %lld\n", reqs, reqs / dur, errors);
        printf("Status codes:  2xx=%lld 3xx=%lld 4xx=%lld 5xx=%lld other=%lld\n", codes[2], codes[3],
               codes[4], codes[5], codes[0] + codes[1]);
        printf("Transfer:      %.2f MiB total, %.2f MiB/s aggregate\n", total_mb, total_mb / dur);
        printf("Per-conn MiB/s: min %.3f  avg %.3f  median %.3f  max %.3f\n", rmin, ravg, rmed, rmax);
        printf("Latency ms:    avg %.3f  p50 %.3f  p90 %.3f  p99 %.3f  max %.3f\n", lavg, l50, l90, l99,
               lmax);
    }
    return 0;
}
