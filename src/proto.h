#ifndef PROTO_H
#define PROTO_H

#include <stdint.h>

/* Both ends are the same kind of machine, so fields go over the wire as they sit in memory. */

#define DEFAULT_PORT 7333
#define KEYS_FILE "/etc/slashnet/keys"

/*
 * A forwarder holds one session with a server. The session's first connection carries nothing after its
 * greeting: each end learns from it that the other is gone. Every file the forwarder opens belongs to the
 * session and is closed on the owning machine when the session ends. The other connections of the session
 * each carry one request at a time and are kept ready between requests.
 */
enum {
    F_HELLO = 1,  /* first on a connection: start a session. cap: seconds of silence before the other end counts as gone. reply: token names the session */
    F_JOIN,       /* first on a connection: work for the session token names */
    F_PATH,       /* a request on a path. subtype: open, unlink, rename, make, read a link, link. payload: the path, then what came with it. reply: token of the open file, or bytes */
    F_MSG,        /* token: an open file. payload: one raw message. cap: caller's reply buffer. reply: status and reply bytes */
    F_POLL,       /* token. arg: poll events. cap: timeout in ms, or FOREVER. reply: status is revents */
    F_CANCEL,     /* token and request name a request still running, token 0 one on a path; interrupt it */
    F_CLOSE       /* token: close the file */
};
/* Every frame from F_PATH on is sent for a caller and carries that caller's priority. */

#define FOREVER 0xffffffffu

struct frame {
    uint32_t kind;
    uint32_t request;
    int64_t  status;
    uint32_t error;
    uint32_t len;
    uint32_t cap;
    uint32_t arg;       /* F_PATH: ioflag */
    uint64_t token;
    uint32_t mode;
    uint32_t prio;      /* the priority of the caller the frame is sent for */
    uint32_t file_type; /* this and the rest: F_PATH, as they came in the caller's connect message */
    uint16_t subtype;
    uint16_t sflag;
    uint16_t path_len;  /* bytes of the payload that are the path, with its end */
    uint16_t extra_type;
};

#endif
