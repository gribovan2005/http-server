#ifndef FDSET_H
#define FDSET_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>

typedef struct {
    uint8_t *bits;
    size_t cap;
} fdset_t;

static inline size_t fdset_bytes(int nfds)
{
    return ((size_t)nfds + 63) / 64 * 8;
}

static inline int fdset_init(fdset_t *s, int max_fds)
{
    s->cap = fdset_bytes(max_fds);
    if (s->cap < sizeof(fd_set))
        s->cap = sizeof(fd_set);
    s->bits = calloc(1, s->cap);
    return s->bits ? 0 : -1;
}

static inline void fdset_free(fdset_t *s)
{
    free(s->bits);
    s->bits = NULL;
    s->cap = 0;
}

static inline void fdset_clear(fdset_t *s, int nfds)
{
    size_t n = fdset_bytes(nfds);
    memset(s->bits, 0, n < s->cap ? n : s->cap);
}

static inline void fdset_add(fdset_t *s, int fd)
{
    s->bits[fd >> 3] |= (uint8_t)(1u << (fd & 7));
}

static inline int fdset_has(const fdset_t *s, int fd)
{
    return (s->bits[fd >> 3] >> (fd & 7)) & 1;
}

static inline fd_set *fdset_raw(fdset_t *s)
{
    return (fd_set *)(void *)s->bits;
}

#endif
