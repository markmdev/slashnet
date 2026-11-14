#ifndef PROTO_H
#define PROTO_H

#include <errno.h>
#include <stdint.h>
#include <unistd.h>

/* Both ends are the same kind of machine in this test, so fields go over the wire as they sit in memory. */

#define FWD_PORT 7333

enum {
    F_OPEN = 1,   /* payload: path. arg: ioflag. mode: mode. reply: token */
    F_ATTACH,     /* token: use this open file on this connection too */
    F_MSG,        /* payload: one raw message. cap: caller's reply buffer. reply: status and reply bytes */
    F_POLL,       /* arg: poll events. cap: timeout in ms, or FOREVER. reply: status is revents */
    F_CANCEL      /* token and request name a request still running; interrupt it */
};

#define FOREVER 0xffffffffu

struct frame {
    uint32_t kind;
    uint32_t request;
    int64_t  status;
    uint32_t error;
    uint32_t len;
    uint32_t cap;
    uint32_t arg;
    uint64_t token;
    uint32_t mode;
    uint32_t prio;      /* the priority the caller sent its message at */
};

static inline int readn(int s, void *buf, size_t n)
{
    char *p = buf;
    while (n) {
        ssize_t r = read(s, p, n);
        if (r == -1 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static inline int writen(int s, const void *buf, size_t n)
{
    const char *p = buf;
    while (n) {
        ssize_t r = write(s, p, n);
        if (r == -1 && errno == EINTR) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

#endif
