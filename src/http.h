#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>
#include <sys/types.h>

#define HTTP_REQ_MAX 8192
#define HTTP_OUT_MAX 16384
#define HTTP_URI_MAX 2048

typedef struct {
    int status;
    int keep_alive;
    int head;
    int fd;
    off_t off;
    off_t end;
    off_t length;
    char method[16];
    char target[256];
    char version[16];
} http_req_t;

void http_req_reset(http_req_t *r);
ssize_t http_find_end(const char *buf, size_t len);
size_t http_process(const char *buf, size_t len, http_req_t *r, char *out, size_t cap);
size_t http_error(int status, http_req_t *r, char *out, size_t cap);
const char *http_reason(int status);

#endif
