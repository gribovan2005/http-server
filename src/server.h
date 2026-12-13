#ifndef SERVER_H
#define SERVER_H

#include <limits.h>
#include <signal.h>
#include <stddef.h>

#define SERVER_NAME "pselect-httpd"
#define SERVER_VERSION "2.0"

typedef struct {
    char host[64];
    char port[16];
    char root[PATH_MAX];
    size_t root_len;
    int workers;
    char log_path[PATH_MAX];
    int log_level;
    int log_stderr;
    int max_conn;
    int timeout_sec;
    char user[64];
    int max_fds;
} config_t;

extern config_t g_cfg;
extern volatile sig_atomic_t g_stop;
extern volatile sig_atomic_t g_reopen;

#endif
