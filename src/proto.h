#ifndef PROTO_H
#define PROTO_H

#include <stdint.h>

/* Both ends are the same kind of machine in this test, so fields go over the wire as they sit in memory. */

#define DEFAULT_PORT 7333
#define KEYS_FILE "/etc/slashnet/keys"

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

#endif
