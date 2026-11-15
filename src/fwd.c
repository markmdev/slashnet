/*
 * The forwarder: a resource manager at /net/<name>. A program that opens /net/<name>/dev/ser1 gets
 * a file descriptor here; every io message it then sends (read, write, devctl, stat, lseek, ...)
 * is handed whole to the server on the other machine, and the server's answer is replied back.
 * No call is interpreted here, so a driver's own device-control commands pass through untouched.
 * Each message carries its caller's priority. Nothing else about the caller is sent: the other
 * machine decides what this machine's key may open and which user its calls run as.
 *
 * All of it happens inside one session with the other machine. When that machine stops answering,
 * the session is over: every file opened in it returns ESTALE from then on, and nothing is opened
 * again behind a program's back. The next open starts a new session.
 */
struct ocb;
#define RESMGR_OCB_T struct ocb
#define THREAD_POOL_PARAM_T dispatch_context_t

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/iomsg.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/resmgr.h>
#include <sys/socket.h>

#include "keys.h"
#include "link.h"
#include "log.h"
#include "proto.h"
#include "rights.h"
#include "status.h"

#define IDLE    16
#define FLIGHTS 32
#define PIECE   (8u << 20)

/* One connection of the session that carries requests, one at a time. */
struct conn {
    int sock;
    struct link *link;              /* once the other machine has proven its key on it */
    unsigned session;
    struct conn *next, *prev;
};

/* A file open on the other machine. */
struct file {
    uint64_t token;
    unsigned session;               /* the session it was opened in */
    int users;                      /* the program's own handle on it, and the memory manager's when the file is mapped */
};

/* A call on an open file, from when its caller's message is taken until that caller has its answer. */
struct flight {
    int64_t rcvid;
    uint32_t request;
    int sent, gave_up;              /* it went to the other machine; its caller stopped waiting for it */
    struct flight *next;
};

struct ocb {
    struct file *file;
    pthread_mutex_t lock;
    struct flight *flights;
    int unsettled;                  /* calls their callers gave up on that the other machine hasn't answered yet */
    pthread_cond_t settled;
    char *late;                     /* what a read brought back after its caller gave up: the next read's first bytes */
    size_t late_len;
    iofunc_notify_t notify[3];
    pthread_mutex_t watch_lock;     /* one thread at a time starts or stops the watcher */
    pthread_t watcher;
    int watching;
    struct conn *watch_conn;
    uint32_t watch_prio;            /* the highest priority among the callers it waits for */
};

static const char *name, *host;
static struct sockaddr_in server;
static void *setup;
static int patience = 3;            /* seconds without an answer before the other machine counts as gone */
static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t io_funcs;
static iofunc_attr_t mount_attr;

static pthread_mutex_t starting = PTHREAD_MUTEX_INITIALIZER;    /* one thread at a time starts a session */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;        /* guards everything below */
static unsigned sessions;           /* how many there have been: the current one's number */
static int alive;                   /* the current session still stands */
static uint64_t session_token;      /* its name on the other machine */
static struct link *first_link;     /* its first connection, which only tells us when the other machine is gone */
static struct conn *conns;          /* its connections that carry requests, in use or not */
static struct conn *idle[IDLE];
static int nidle;
static pthread_cond_t wanted = PTHREAD_COND_INITIALIZER;   /* the session has no connection ready */
static int files;                   /* files open in it */
static uint32_t next_request;
static struct { int64_t rcvid; uint32_t request; unsigned session; } opening[FLIGHTS];   /* requests on paths still waiting */
static int trouble;                 /* why the last try to reach the other machine failed, 0 if it didn't */
static time_t tried;                /* when that try was */
static time_t heard;                /* when the other machine last answered */
static unsigned long calls, dropped;    /* requests sent to it, and those that got no answer */
static const char *key_name;
static iofunc_attr_t away_attr;     /* how /net/<name> itself looks while its machine can't be reached */
static resmgr_io_funcs_t away_funcs;

/* A new TCP connection to the other machine's server. -1 with connect()'s own errno when it can't be reached in time. */
static int reach(void)
{
    struct pollfd p = { .events = POLLOUT };
    socklen_t len = sizeof(int);
    int one = 1, err = 0;
    int s = socket(AF_INET, SOCK_STREAM, 0);

    if (s == -1) return -1;
    p.fd = s;
    fcntl(s, F_SETFL, O_NONBLOCK);
    if (connect(s, (struct sockaddr *)&server, sizeof server) == -1 && errno != EINPROGRESS) err = errno;
    else if (poll(&p, 1, patience * 1000) != 1) err = ETIMEDOUT;
    else getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
    if (err) { close(s); errno = err; return -1; }
    fcntl(s, F_SETFL, 0);
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return s;
}

/* The priority this thread runs at now: its caller's, while it handles a caller's message or pulse. */
static uint32_t prio_now(void)
{
    struct sched_param p;
    int policy;

    pthread_getschedparam(pthread_self(), &policy, &p);
    return (uint32_t)p.sched_curpriority;
}

/* One request and its answer on one connection. *data is malloc'd when the answer carries bytes. */
static int exchange(struct link *s, struct frame *f, const void *payload, void **data)
{
    if (data) *data = NULL;
    if (link_write(s, f, sizeof *f) || (f->len && link_write(s, payload, f->len))) return -1;
    if (link_read(s, f, sizeof *f)) return -1;
    if (f->len) {
        void *buf = malloc(f->len);
        if (!buf || link_read(s, buf, f->len)) { free(buf); return -1; }
        if (data) *data = buf; else free(buf);
    }
    return 0;
}

/* The greeting on a new connection, answered within the time limit. */
static int greet(struct link *l, struct frame *f)
{
    if (link_write(l, f, sizeof *f) || !link_wait(l, patience * 1000) || link_read(l, f, sizeof *f) || f->error) return -1;
    return 0;
}

static void unlist(struct conn *c)
{
    if (c->prev) c->prev->next = c->next; else conns = c->next;
    if (c->next) c->next->prev = c->prev;
}

/* The session is over: the other machine stopped answering, or its server went away. */
static void lost(unsigned session, const char *why)
{
    struct conn *c;
    int n;

    pthread_mutex_lock(&lock);
    if (!alive || session != sessions) { pthread_mutex_unlock(&lock); return; }
    alive = 0;
    n = files;
    /* Every call still waiting on the other machine comes back now, and its caller gets ESTALE. */
    shutdown(link_sock(first_link), SHUT_RDWR);
    for (c = conns; c; c = c->next) shutdown(c->sock, SHUT_RDWR);
    while (nidle) {
        c = idle[--nidle];
        unlist(c);
        link_close(c->link);
        free(c);
    }
    pthread_mutex_unlock(&lock);
    say(SLOG2_ERROR, "/net/%s: lost %s: %s. Files open there (%d) return ESTALE until they are opened again", name, host, why, n);
}

struct minded { unsigned session; struct link *link; };

/* Waits on the session's first connection, where nothing is ever sent: the wait ends when the other machine is gone. */
static void *mind(void *arg)
{
    struct minded *m = arg;
    char byte;

    link_read(m->link, &byte, 1);
    lost(m->session, errno == ETIMEDOUT ? "it stopped answering" : "its server closed the connection");
    link_close(m->link);
    free(m);
    return NULL;
}

/* The number of the session with the other machine, started now if there is none. 0 with errno when it can't be reached. */
static unsigned session_now(void)
{
    struct frame f = { .kind = F_HELLO, .cap = (uint32_t)patience };
    struct minded *m = NULL;
    struct link *l = NULL;
    pthread_attr_t attr;
    pthread_t t;
    unsigned session;
    int err = 0, s;

    pthread_mutex_lock(&starting);
    pthread_mutex_lock(&lock);
    session = alive ? sessions : 0;
    pthread_mutex_unlock(&lock);
    if (session) { pthread_mutex_unlock(&starting); return session; }

    if ((s = reach()) == -1) err = errno;
    else if (!(l = link_open(setup, s, 0, patience))) { err = errno; close(s); }
    else if (greet(l, &f)) err = EHOSTDOWN;
    else if (!(m = malloc(sizeof *m))) err = ENOMEM;
    if (err) {
        link_close(l);
        if (err != trouble)
            say(SLOG2_ERROR, "/net/%s: can't reach %s port %d: %s", name, host, ntohs(server.sin_port),
                err == EACCES ? "it doesn't take this key" : strerror(err));
        trouble = err;
        tried = time(NULL);
        pthread_mutex_unlock(&starting);
        errno = err;
        return 0;
    }
    link_watch(l, patience);
    pthread_mutex_lock(&lock);
    first_link = l;
    session_token = f.token;
    files = 0;
    alive = 1;
    heard = time(NULL);
    m->session = session = ++sessions;
    m->link = l;
    pthread_cond_signal(&wanted);
    pthread_mutex_unlock(&lock);
    say(SLOG2_INFO, "/net/%s: %s %s", name, host, session > 1 || trouble ? "answers again" : "answers");
    trouble = 0;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &attr, mind, m)) { lost(session, "no thread to watch it"); link_close(l); free(m); session = 0; errno = EAGAIN; }
    pthread_attr_destroy(&attr);
    pthread_mutex_unlock(&starting);
    return session;
}

/*
 * One more connection of the session, with the key proven on it. The other machine does that much at its server's own
 * priority, because no caller's priority counts there before the key is proven. So it can take as long as that
 * machine's other work lets it, and it is tried again for as long as the session stands: only the session's first
 * connection says that the machine is gone. NULL when the session is over.
 */
static struct conn *join(unsigned session)
{
    for (;;) {
        struct frame f = { .kind = F_JOIN };
        struct conn *c;
        int ours;

        pthread_mutex_lock(&lock);
        ours = alive && session == sessions;
        pthread_mutex_unlock(&lock);
        if (!ours || !(c = calloc(1, sizeof *c))) return NULL;
        c->session = session;
        if ((c->sock = reach()) != -1) {
            pthread_mutex_lock(&lock);
            if ((ours = alive && session == sessions)) {
                f.token = session_token;
                c->next = conns;
                if (conns) conns->prev = c;
                conns = c;
            }
            pthread_mutex_unlock(&lock);
            if (ours) {
                if ((c->link = link_open(setup, c->sock, 0, 0)) && !greet(c->link, &f)) return c;
                pthread_mutex_lock(&lock);
                unlist(c);
                pthread_mutex_unlock(&lock);
            }
            if (c->link) link_close(c->link);
            else close(c->sock);
        }
        free(c);
        usleep(100000);
    }
}

/* A connection of this session that nobody else is using: one kept ready, or a new one. NULL when the session is over. */
static struct conn *borrow(unsigned session)
{
    struct conn *c = NULL;

    pthread_mutex_lock(&lock);
    if (alive && session == sessions && nidle) {
        c = idle[--nidle];
        if (!nidle) pthread_cond_signal(&wanted);
    }
    pthread_mutex_unlock(&lock);
    return c ? c : join(session);
}

static void give_back(struct conn *c, int broken)
{
    pthread_mutex_lock(&lock);
    if (!broken && alive && c->session == sessions && nidle < IDLE) {
        idle[nidle++] = c;
        pthread_mutex_unlock(&lock);
        return;
    }
    unlist(c);
    pthread_mutex_unlock(&lock);
    link_close(c->link);
    free(c);
}

/* Keeps one proven connection ready ahead of need, so a call that needs one more than are open doesn't wait while the
   other machine proves a new one. */
static void *stock(void *arg)
{
    (void)arg;
    for (;;) {
        struct conn *c;
        unsigned session;

        pthread_mutex_lock(&lock);
        while (!alive || nidle) pthread_cond_wait(&wanted, &lock);
        session = sessions;
        pthread_mutex_unlock(&lock);
        if ((c = join(session))) give_back(c, 0);
        else usleep(100000);
    }
    return NULL;
}

/* For the status file: one more request sent, and whether its answer came. */
static void count(int failed)
{
    pthread_mutex_lock(&lock);
    calls++;
    if (failed) dropped++;
    else heard = time(NULL);
    pthread_mutex_unlock(&lock);
}

static void ocb_free(struct ocb *o)
{
    pthread_cond_destroy(&o->settled);
    pthread_mutex_destroy(&o->watch_lock);
    pthread_mutex_destroy(&o->lock);
    free(o->late);
    free(o);
}

/* A read of the file from where it stands: not one that names its own place in the file, and not part of a combined message. */
static int plain_read(const void *msg, uint32_t len)
{
    const struct _io_read *r = msg;
    return len >= sizeof *r && (r->type == _IO_READ || r->type == _IO_READ64) && !(r->combine_len & _IO_COMBINE_FLAG)
        && (r->xtype & _IO_XTYPE_MASK) == _IO_XTYPE_NONE;
}

/*
 * A file is put back where it stood before a read nobody took. 1 when it could be, 0 when it is not a file that
 * can be moved (a serial port, a pipe), -1 when the connection is gone.
 */
static int unread(struct conn *c, struct ocb *o, uint32_t prio, uint32_t n)
{
    struct _io_lseek back = { .type = _IO_LSEEK, .combine_len = sizeof back, .whence = SEEK_CUR, .offset = (uint64_t)-(int64_t)n };
    struct frame f = { .kind = F_MSG, .token = o->file->token, .len = sizeof back, .cap = sizeof(uint64_t), .prio = prio };

    pthread_mutex_lock(&lock);
    f.request = ++next_request;
    pthread_mutex_unlock(&lock);
    if (exchange(c->link, &f, &back, NULL)) return -1;
    return !f.error;
}

static void landed(struct ocb *o, struct flight *fl)
{
    struct flight **p;

    for (p = &o->flights; *p != fl; p = &(*p)->next);
    *p = fl->next;
}

/*
 * One request on an open file and its answer. Returns the errno for the caller; *reply is malloc'd when the answer
 * carries bytes. Returns _RESMGR_NOREPLY when the caller was answered already: it gave up waiting (its own time
 * limit, or a signal; see fwd_unblock()), or an earlier read's kept bytes were its answer.
 */
static int call(resmgr_context_t *ctp, struct ocb *o, struct frame *f, const void *payload, void **reply)
{
    unsigned session = o->file->session;
    struct flight me = { .rcvid = ctp ? ctp->rcvid : 0 };
    uint32_t len = f->len, prio = f->prio;
    struct conn *c = NULL;
    struct _msg_info info;
    int failed = 0, answered = 0, stands;

    if (reply) *reply = NULL;
    f->token = o->file->token;
    /* Numbered across all files: the memory manager's handle on a file shares its token with the program's own. */
    pthread_mutex_lock(&lock);
    f->request = me.request = ++next_request;
    pthread_mutex_unlock(&lock);

    pthread_mutex_lock(&o->lock);
    if (ctp) {
        me.next = o->flights;
        o->flights = &me;
        /* A caller that gave up before this call was listed: its pulse found nothing to stop. */
        if (MsgInfo(ctp->rcvid, &info) != -1 && (info.flags & _NTO_MI_UNBLOCK_REQ)) {
            MsgError(ctp->rcvid, EINTR);
            me.gave_up = 1;
        }
        /* A call its caller gave up on, not yet answered by the other machine, comes first: a read's bytes must not
           overtake it. This one waits for it, and its own caller can give up meanwhile. */
        while (o->unsettled && !me.gave_up) pthread_cond_wait(&o->settled, &o->lock);
        pthread_mutex_lock(&lock);
        stands = alive && session == sessions;
        pthread_mutex_unlock(&lock);
        /* Bytes kept from a session that is over are not this file's any more. */
        if (!stands) { free(o->late); o->late = NULL; o->late_len = 0; }
        if (!me.gave_up && o->late && plain_read(payload, len)) {
            /* What an earlier read brought back after its caller had given up is this read's answer. */
            const struct _io_read64 *r = payload;
            size_t n = (r->type == _IO_READ64 && r->nbytes_hi) || r->nbytes > o->late_len ? o->late_len : r->nbytes;

            MsgReply(ctp->rcvid, (long)n, o->late, n);
            o->late_len -= n;
            if (o->late_len) memmove(o->late, o->late + n, o->late_len);
            else { free(o->late); o->late = NULL; }
            answered = 1;
        }
    }
    me.sent = !me.gave_up && !answered;
    if (ctp && !me.sent) landed(o, &me);
    pthread_mutex_unlock(&o->lock);

    if (me.sent) {
        if ((c = borrow(session))) {
            failed = exchange(c->link, f, payload, reply);
            count(failed);
        }
        pthread_mutex_lock(&o->lock);
        if (me.gave_up) {
            /* Bytes came back for a caller that is gone. A file is put back where it stood; what a device handed over
               can't be put back, so it is kept and is the file's next read. The calls behind this one wait meanwhile. */
            if (c && !failed && !f->error && f->len && reply && plain_read(payload, len)) {
                int moved;

                pthread_mutex_unlock(&o->lock);
                if ((moved = unread(c, o, prio, f->len)) == -1) failed = 1;
                pthread_mutex_lock(&o->lock);
                if (!moved) {
                    char *all = realloc(o->late, o->late_len + f->len);
                    if (all) {
                        memcpy(all + o->late_len, *reply, f->len);
                        o->late = all;
                        o->late_len += f->len;
                        iofunc_notify_trigger(o->notify, 1, IOFUNC_NOTIFY_INPUT);
                    }
                }
            }
            o->unsettled--;
            pthread_cond_broadcast(&o->settled);
        }
        /* Off the list in the step that decided it: a caller that gives up from here on gets the answer that came. */
        if (ctp) landed(o, &me);
        pthread_mutex_unlock(&o->lock);
        if (c) give_back(c, failed);
        if (failed) lost(session, "a call got no answer");
    }
    if (me.gave_up || answered) {
        if (reply) { free(*reply); *reply = NULL; }
        return _RESMGR_NOREPLY;
    }
    return !c || failed ? ESTALE : (int)f->error;
}

/*
 * A request on a path, handed whole to the other machine: the path, what came with it, and the fields of the
 * caller's connect message. Returns the errno for the caller; *session is the session it was answered in.
 */
static int path_call(resmgr_context_t *ctp, const struct _io_connect *in, const void *extra, size_t extra_len,
                     struct frame *f, void **reply, unsigned *session)
{
    size_t path_len = strlen(in->path) + 1;
    struct conn *c;
    char *payload;
    unsigned s;
    int failed, slot;

    if (reply) *reply = NULL;
    if (!(s = session_now())) return errno;
    if (!(payload = malloc(path_len + extra_len))) return ENOMEM;
    memcpy(payload, in->path, path_len);
    if (extra_len) memcpy(payload + path_len, extra, extra_len);
    f->kind = F_PATH;
    f->arg = in->ioflag;
    f->mode = in->mode;
    f->prio = (uint32_t)ctp->info.priority;
    f->file_type = in->file_type;
    f->subtype = in->subtype;
    f->sflag = in->sflag;
    f->extra_type = in->extra_type;
    f->path_len = (uint16_t)path_len;
    f->len = (uint32_t)(path_len + extra_len);

    if (!(c = borrow(s))) { free(payload); return EHOSTDOWN; }
    pthread_mutex_lock(&lock);
    f->request = ++next_request;
    for (slot = FLIGHTS - 1; slot >= 0 && opening[slot].rcvid; slot--);
    if (slot >= 0) {
        opening[slot].rcvid = ctp->rcvid;
        opening[slot].request = f->request;
        opening[slot].session = s;
    }
    pthread_mutex_unlock(&lock);

    failed = exchange(c->link, f, payload, reply);
    count(failed);

    pthread_mutex_lock(&lock);
    if (slot >= 0) opening[slot].rcvid = 0;
    pthread_mutex_unlock(&lock);
    free(payload);
    give_back(c, failed);
    if (failed) { lost(s, "a request got no answer"); return EHOSTDOWN; }
    if (session) *session = s;
    return (int)f->error;
}

static int remote_poll(struct ocb *o, struct link *s, short events, uint32_t timeout, uint32_t prio, short *revents)
{
    struct frame f = { .kind = F_POLL, .token = o->file->token, .arg = (uint32_t)events, .cap = timeout, .prio = prio };

    if (exchange(s, &f, NULL, NULL)) return EIO;
    if (f.error) return (int)f.error;
    *revents = (short)f.status;
    return EOK;
}

static short armed_events(struct ocb *o)
{
    short events = 0;

    if (IOFUNC_NOTIFY_INPUT_CHECK(o->notify, 1, 0)) events |= POLLIN | POLLRDNORM;
    if (IOFUNC_NOTIFY_OUTPUT_CHECK(o->notify, 1)) events |= POLLOUT | POLLWRNORM;
    if (IOFUNC_NOTIFY_OBAND_CHECK(o->notify, 1, 0)) events |= POLLPRI | POLLRDBAND;
    return events;
}

static int conditions(short revents)
{
    int trig = 0;

    if (revents & (POLLIN | POLLRDNORM | POLLHUP | POLLERR)) trig |= _NOTIFY_COND_INPUT;
    if (revents & (POLLOUT | POLLWRNORM)) trig |= _NOTIFY_COND_OUTPUT;
    if (revents & (POLLPRI | POLLRDBAND)) trig |= _NOTIFY_COND_OBAND;
    return trig;
}

static void wake(struct ocb *o, int trig)
{
    pthread_mutex_lock(&o->lock);
    if (trig & _NOTIFY_COND_INPUT) iofunc_notify_trigger(o->notify, 1, IOFUNC_NOTIFY_INPUT);
    if (trig & _NOTIFY_COND_OUTPUT) iofunc_notify_trigger(o->notify, 1, IOFUNC_NOTIFY_OUTPUT);
    if (trig & _NOTIFY_COND_OBAND) iofunc_notify_trigger(o->notify, 1, IOFUNC_NOTIFY_OBAND);
    pthread_mutex_unlock(&o->lock);
}

/* Waits on the other machine for what local clients are armed for, and wakes them when it happens. */
static void *watch(void *arg)
{
    struct ocb *o = arg;

    for (;;) {
        short events, revents = 0;
        int trig;

        pthread_mutex_lock(&o->lock);
        if (!(events = armed_events(o))) o->watch_prio = 0;
        pthread_mutex_unlock(&o->lock);
        if (!events) break;
        /* When the wait can't go on, everyone waiting is woken: their next call tells them why. */
        if (remote_poll(o, o->watch_conn->link, events, FOREVER, o->watch_prio, &revents) != EOK) trig = ~0;
        else trig = conditions(revents);
        wake(o, trig);
        if (trig == ~0) break;
    }
    return NULL;
}

static void stop_watcher(struct ocb *o)
{
    if (!o->watching) return;
    shutdown(link_sock(o->watch_conn->link), SHUT_RDWR);
    pthread_join(o->watcher, NULL);
    give_back(o->watch_conn, 1);
    o->watching = 0;
}

/* select(), poll() and ionotify() arrive here. */
static int fwd_notify(resmgr_context_t *ctp, io_notify_t *msg, struct ocb *o)
{
    short revents = 0;
    struct conn *c;
    int err, armed = 0, result;

    if (!(c = borrow(o->file->session))) return ESTALE;
    err = remote_poll(o, c->link, POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM | POLLPRI | POLLRDBAND, 0, (uint32_t)ctp->info.priority, &revents);
    give_back(c, err == EIO);
    if (err == EIO) { lost(o->file->session, "a call got no answer"); return ESTALE; }
    if (err != EOK) return err;

    pthread_mutex_lock(&o->lock);
    result = iofunc_notify(ctp, msg, o->notify, conditions(revents) | (o->late ? _NOTIFY_COND_INPUT : 0), NULL, &armed);
    if (armed && (uint32_t)ctp->info.priority > o->watch_prio) o->watch_prio = (uint32_t)ctp->info.priority;
    pthread_mutex_unlock(&o->lock);

    if (armed) {
        /* A new watcher each time: the one already waiting may be waiting for something else. */
        pthread_mutex_lock(&o->watch_lock);
        stop_watcher(o);
        if ((o->watch_conn = borrow(o->file->session))) {
            if (pthread_create(&o->watcher, NULL, watch, o) == 0) o->watching = 1;
            else give_back(o->watch_conn, 0);
        }
        /* With nobody to watch for it, the caller is woken now rather than left to wait for good: its next call says why. */
        if (!o->watching) wake(o, ~0);
        pthread_mutex_unlock(&o->watch_lock);
    }
    return result;
}

/* One more handle on an open file. The file is closed on the other machine when its last handle is. */
static struct ocb *handle_on(struct file *file)
{
    struct ocb *o = calloc(1, sizeof *o);

    pthread_mutex_lock(&lock);
    if (o) file->users++;
    pthread_mutex_unlock(&lock);
    if (!o) return NULL;
    o->file = file;
    pthread_mutex_init(&o->lock, NULL);
    pthread_mutex_init(&o->watch_lock, NULL);
    pthread_cond_init(&o->settled, NULL);
    IOFUNC_NOTIFY_INIT(o->notify);
    return o;
}

static int fwd_close_ocb(resmgr_context_t *ctp, void *reserved, struct ocb *o)
{
    struct frame f = { .kind = F_CLOSE, .prio = (uint32_t)ctp->info.priority };
    int last;

    (void)reserved;
    pthread_mutex_lock(&o->watch_lock);
    stop_watcher(o);
    pthread_mutex_unlock(&o->watch_lock);
    pthread_mutex_lock(&o->lock);
    iofunc_notify_remove(ctp, o->notify);
    pthread_mutex_unlock(&o->lock);
    pthread_mutex_lock(&lock);
    last = --o->file->users == 0;
    pthread_mutex_unlock(&lock);
    /* A file from a session that is over was closed on the other machine when the session ended. */
    if (last) {
        if (call(NULL, o, &f, NULL, NULL) != ESTALE) {
            pthread_mutex_lock(&lock);
            if (alive && o->file->session == sessions) files--;
            pthread_mutex_unlock(&lock);
        }
        free(o->file);
    }
    ocb_free(o);
    return EOK;
}

/*
 * `ls -l /net` asks about /net/<name> itself, without reading it. While the machine can't be reached that still gets
 * an answer: a folder nobody may enter, dated when the machine last answered. Everything else says why it failed.
 */
static int away_open(resmgr_context_t *ctp, io_open_t *msg)
{
    iofunc_ocb_t *ocb = NULL;
    int err;

    iofunc_attr_lock(&away_attr);
    pthread_mutex_lock(&lock);
    away_attr.mtime = away_attr.atime = away_attr.ctime = heard;
    pthread_mutex_unlock(&lock);
    away_attr.flags &= ~(IOFUNC_ATTR_MTIME | IOFUNC_ATTR_ATIME | IOFUNC_ATTR_CTIME);
    if (!(err = iofunc_open(ctp, msg, &away_attr, NULL, NULL)) && !(ocb = iofunc_ocb_calloc(ctp, &away_attr))) err = ENOMEM;
    if (ocb && (err = iofunc_ocb_attach(ctp, msg, ocb, &away_attr, &away_funcs))) iofunc_ocb_free(ocb);
    iofunc_attr_unlock(&away_attr);
    return err;
}

static int fwd_open(resmgr_context_t *ctp, io_open_t *msg, RESMGR_HANDLE_T *handle, void *extra)
{
    int about_machine = !msg->connect.path[0] && !(msg->connect.ioflag & (_IO_FLAG_RD | _IO_FLAG_WR));
    struct frame f = { 0 };
    struct file *file;
    struct ocb *o;
    int err, away;

    (void)handle;
    (void)extra;
    if (msg->connect.extra_type != _IO_CONNECT_EXTRA_NONE) return ENOTSUP;
    /* A machine that didn't answer a moment ago isn't tried again just to be listed. */
    pthread_mutex_lock(&lock);
    away = !alive && trouble && time(NULL) - tried < patience;
    pthread_mutex_unlock(&lock);
    if (about_machine && away) return away_open(ctp, msg);
    if (!(file = calloc(1, sizeof *file))) return ENOMEM;
    if (!(o = handle_on(file))) { free(file); return ENOMEM; }
    if ((err = path_call(ctp, &msg->connect, NULL, 0, &f, NULL, &file->session))) {
        ocb_free(o);
        free(file);
        pthread_mutex_lock(&lock);
        away = !alive;
        pthread_mutex_unlock(&lock);
        return about_machine && away ? away_open(ctp, msg) : err;
    }
    file->token = f.token;
    pthread_mutex_lock(&lock);
    if (alive && file->session == sessions) files++;
    pthread_mutex_unlock(&lock);
    if (resmgr_open_bind(ctp, o, NULL) == -1) {
        err = errno;
        fwd_close_ocb(ctp, NULL, o);
        return err;
    }
    return EOK;
}

static int fwd_path(resmgr_context_t *ctp, const struct _io_connect *in, const char *with)
{
    struct frame f = { 0 };
    return path_call(ctp, in, with, with ? strlen(with) + 1 : 0, &f, NULL, NULL);
}

/* The client gave up on an open, or another request on a path, that is still waiting on the other machine. */
static int fwd_unblock_path(resmgr_context_t *ctp, io_pulse_t *msg, RESMGR_HANDLE_T *handle, void *reserved)
{
    struct frame f = { .kind = F_CANCEL, .prio = prio_now() };
    struct conn *c;
    unsigned session = 0;
    int i;

    (void)msg;
    (void)handle;
    (void)reserved;
    pthread_mutex_lock(&lock);
    for (i = 0; i < FLIGHTS; i++)
        if (opening[i].rcvid == ctp->rcvid) { f.request = opening[i].request; session = opening[i].session; break; }
    pthread_mutex_unlock(&lock);
    if (session && (c = borrow(session))) give_back(c, exchange(c->link, &f, NULL, NULL));
    return _RESMGR_NOREPLY;
}

static int fwd_unlink(resmgr_context_t *ctp, io_unlink_t *msg, RESMGR_HANDLE_T *handle, void *reserved)
{
    (void)handle;
    (void)reserved;
    return fwd_path(ctp, &msg->connect, NULL);
}

static int fwd_mknod(resmgr_context_t *ctp, io_mknod_t *msg, RESMGR_HANDLE_T *handle, void *reserved)
{
    (void)handle;
    (void)reserved;
    return fwd_path(ctp, &msg->connect, NULL);
}

/* The old name comes with the new one, as a path under this place in /net, the way the new one does. */
static int fwd_rename(resmgr_context_t *ctp, io_rename_t *msg, RESMGR_HANDLE_T *handle, io_rename_extra_t *extra)
{
    (void)handle;
    return fwd_path(ctp, &msg->connect, extra->path);
}

/* With the new name comes a symbolic link's text, as written, or the first name of a file that gets a second one. */
static int fwd_link(resmgr_context_t *ctp, io_link_t *msg, RESMGR_HANDLE_T *handle, io_link_extra_t *extra)
{
    (void)handle;
    if (msg->connect.extra_type != _IO_CONNECT_EXTRA_SYMLINK && msg->connect.extra_type != _IO_CONNECT_EXTRA_LINK) return ENOTSUP;
    return fwd_path(ctp, &msg->connect, extra->path);
}

static int fwd_readlink(resmgr_context_t *ctp, io_readlink_t *msg, RESMGR_HANDLE_T *handle, void *reserved)
{
    struct frame f = { .cap = PATH_MAX };
    uint8_t eflag = msg->connect.eflag;
    void *text;
    iov_t iov[2];
    int err;

    (void)handle;
    (void)reserved;
    if ((err = path_call(ctp, &msg->connect, NULL, 0, &f, &text, NULL))) { free(text); return err; }
    memset(&msg->link_reply, 0, sizeof msg->link_reply);
    msg->link_reply.eflag = eflag;
    msg->link_reply.path_len = (uint16_t)f.len;
    SETIOV(&iov[0], &msg->link_reply, sizeof msg->link_reply);
    SETIOV(&iov[1], text, f.len);
    MsgReplyv(ctp->rcvid, EOK, iov, 2);
    free(text);
    return _RESMGR_NOREPLY;
}

/* Hands one whole message to the other machine and replies with its answer. Frees msg. */
static int forward(resmgr_context_t *ctp, struct ocb *o, void *msg, size_t total)
{
    struct frame f = { .kind = F_MSG, .cap = (uint32_t)ctp->info.dstmsglen, .len = (uint32_t)total, .prio = (uint32_t)ctp->info.priority };
    void *reply;
    int err = call(ctp, o, &f, msg, &reply);

    free(msg);
    if (err == EOK) MsgReply(ctp->rcvid, f.status, reply, f.len);
    else if (err != _RESMGR_NOREPLY) MsgError(ctp->rcvid, err);
    free(reply);
    return _RESMGR_NOREPLY;
}

/* A write too big for one frame goes over in pieces, each a whole write message of its own. */
static int write_in_pieces(resmgr_context_t *ctp, struct ocb *o, size_t total)
{
    struct _io_write head;
    struct _xtype_offset at = { 0 };
    size_t start = sizeof head, left, done = 0;
    char *piece;
    int positioned, err = EOK;

    if (resmgr_msgget(ctp, &head, sizeof head, 0) != sizeof head) return EFAULT;
    positioned = (head.xtype & _IO_XTYPE_MASK) == _IO_XTYPE_OFFSET;
    if (positioned) {
        if (resmgr_msgget(ctp, &at, sizeof at, start) != sizeof at) return EFAULT;
        start += sizeof at;
    }
    if (!(piece = malloc(start + PIECE))) return ENOMEM;
    for (left = total - start; left; ) {
        struct frame f = { .kind = F_MSG, .prio = (uint32_t)ctp->info.priority };
        size_t n = left < PIECE ? left : PIECE;

        head.nbytes = (uint32_t)n;
        head.zero = 0;      /* in the 64-bit form of the message these are the length's high bits */
        memcpy(piece, &head, sizeof head);
        if (positioned) memcpy(piece + sizeof head, &at, sizeof at);
        if (resmgr_msgget(ctp, piece + start, n, start + done) != (ssize_t)n) { err = EFAULT; break; }
        f.len = (uint32_t)(start + n);
        if ((err = call(ctp, o, &f, piece, NULL))) break;
        done += (size_t)f.status;
        at.offset += f.status;
        left -= n;
        if ((size_t)f.status < n) break;
    }
    free(piece);
    if (err == _RESMGR_NOREPLY || (err && !done)) return err;
    MsgReply(ctp->rcvid, (long)done, NULL, 0);
    return _RESMGR_NOREPLY;
}

static int relay(resmgr_context_t *ctp, void *vmsg, struct ocb *o)
{
    struct _io_combine *hdr = vmsg;
    size_t total;
    void *msg;

    if (hdr->combine_len & _IO_COMBINE_FLAG) total = hdr->combine_len & ~_IO_COMBINE_FLAG;
    else total = (size_t)ctp->info.srcmsglen - ctp->offset;
    if (total < sizeof *hdr) return EBADMSG;
    if (total > PIECE) {
        if (hdr->type == _IO_WRITE || hdr->type == _IO_WRITE64) return write_in_pieces(ctp, o, total);
        return EMSGSIZE;
    }
    if (!(msg = malloc(total))) return ENOMEM;
    if (resmgr_msgget(ctp, msg, total, 0) != (ssize_t)total) { free(msg); return EFAULT; }
    return forward(ctp, o, msg, total);
}

/* A program's own message, sent on a file it opened here: the kind a service registered by name takes. */
static int fwd_own(message_context_t *ctp, int code, unsigned flags, void *handle)
{
    struct ocb *o = resmgr_ocb(ctp);
    size_t total = (size_t)ctp->info.srcmsglen;
    void *msg;
    int err;

    (void)code;
    (void)flags;
    (void)handle;
    if (!o) err = ENOSYS;
    else if (total > PIECE) err = EMSGSIZE;
    else if (!(msg = malloc(total))) err = ENOMEM;
    else if (MsgRead(ctp->rcvid, msg, total, 0) != (ssize_t)total) { free(msg); err = EFAULT; }
    else err = forward(ctp, o, msg, total);
    if (err != _RESMGR_NOREPLY) MsgError(ctp->rcvid, err);
    return 0;
}

/*
 * The caller gave up on a call that is still waiting on the other machine: its own time limit ran out, or a signal
 * came. It is answered now, as a driver on this machine would answer it, whatever the link is doing. Then the call
 * is interrupted on the other machine, and its thread here takes the answer when it comes: see call(). The file's
 * close handler isn't run while that thread is still inside its own handler, so the file outlives it.
 */
static int fwd_unblock(resmgr_context_t *ctp, io_pulse_t *msg, struct ocb *o)
{
    struct frame f = { .kind = F_CANCEL, .token = o->file->token, .prio = prio_now() };
    unsigned session = o->file->session;
    struct _msg_info info;
    struct flight *fl;
    struct conn *c;
    int found = 0, sent = 0;

    (void)msg;
    if (MsgInfo(ctp->rcvid, &info) == -1 || !(info.flags & _NTO_MI_UNBLOCK_REQ)) return _RESMGR_NOREPLY;
    pthread_mutex_lock(&o->lock);
    for (fl = o->flights; fl; fl = fl->next)
        if (fl->rcvid == ctp->rcvid && !fl->gave_up) {
            f.request = fl->request;
            fl->gave_up = found = 1;
            if ((sent = fl->sent)) o->unsettled++;
            else pthread_cond_broadcast(&o->settled);
            break;
        }
    pthread_mutex_unlock(&o->lock);
    if (!found) return _RESMGR_NOREPLY;
    MsgError(ctp->rcvid, EINTR);
    if (sent && (c = borrow(session))) give_back(c, exchange(c->link, &f, NULL, NULL));
    return _RESMGR_NOREPLY;
}

/* pathconf()'s answer is a number the library replies with itself, once the handler has set it. */
static int fwd_pathconf(resmgr_context_t *ctp, io_pathconf_t *msg, struct ocb *o)
{
    struct frame f = { .kind = F_MSG, .cap = sizeof(long), .len = sizeof msg->i, .prio = (uint32_t)ctp->info.priority };
    struct _io_pathconf ask = msg->i;
    void *value;
    int err;

    ask.combine_len = sizeof ask;
    if ((err = call(ctp, o, &f, &ask, &value)) == EOK) {
        if (f.len == sizeof(long)) _IO_SET_PATHCONF_VALUE(ctp, *(long *)value);
        else err = EINVAL;
    }
    free(value);
    return err;
}

/*
 * A program maps the file into its memory: the memory manager asks, over a connection of its own, to read the
 * file for it. That connection becomes one more handle on the same file, and the pages it asks for are ordinary
 * reads. So a program stored on the other machine can be run from /net, and a file there can be mapped to read.
 */
static int fwd_mmap(resmgr_context_t *ctp, io_mmap_t *msg, struct ocb *o)
{
    size_t size = (size_t)ctp->info.dstmsglen < sizeof(struct _io_mmap_reply_ext) ? sizeof msg->o : sizeof(struct _io_mmap_reply_ext);
    struct ocb *theirs;
    int stale;

    pthread_mutex_lock(&lock);
    stale = !alive || o->file->session != sessions;
    pthread_mutex_unlock(&lock);
    if (stale) return ESTALE;
    if (!(theirs = handle_on(o->file))) return ENOMEM;
    if (resmgr_open_bind(ctp, theirs, &io_funcs) == -1) {
        int err = errno;
        fwd_close_ocb(ctp, NULL, theirs);
        return err;
    }
    memset(msg, 0, size);
    msg->o.allowed_prot = PROT_READ | PROT_EXEC;
    msg->o.coid = ctp->info.coid;
    return _RESMGR_PTR(ctp, msg, size);
}

#define RELAY(name, type) \
    static int fwd_##name(resmgr_context_t *ctp, type *msg, struct ocb *o) { return relay(ctp, msg, o); }

RELAY(read, io_read_t)
RELAY(write, io_write_t)
RELAY(stat, io_stat_t)
RELAY(devctl, io_devctl_t)
RELAY(lseek, io_lseek_t)
RELAY(chmod, io_chmod_t)
RELAY(chown, io_chown_t)
RELAY(utime, io_utime_t)
RELAY(lock, io_lock_t)
RELAY(space, io_space_t)
RELAY(msg, io_msg_t)
RELAY(sync, io_sync_t)
RELAY(acl, io_acl_t)

/* The 64-bit forms of read, write and utime carry the same kind of message; their types are checked on the machine. */
static int fwd_any(resmgr_context_t *ctp, void *msg, struct ocb *o) { return relay(ctp, msg, o); }

/* The text of /dev/slashnet/<name>. */
static size_t status(char *text, size_t size)
{
    char when[32] = "never";
    struct conn *c;
    struct tm tm;
    int n = 0, len;

    pthread_mutex_lock(&lock);
    for (c = conns; c; c = c->next) n++;
    if (heard) strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime_r(&heard, &tm));
    len = snprintf(text, size,
                   "/net/%s is %s port %d, with the key %s\n"
                   "reachable: %s%s\n"
                   "last answered: %s\n"
                   "sessions so far: %u\n"
                   "connections: %d, %d of them idle\n"
                   "open files: %d\n"
                   "calls: %lu, with no answer: %lu\n",
                   name, host, ntohs(server.sin_port), key_name,
                   alive ? "yes" : trouble ? "no: " : "no: not tried since it was lost",
                   alive || !trouble ? "" : trouble == EACCES ? "it doesn't take this key" : strerror(trouble),
                   when, sessions, alive ? n + 1 : 0, alive ? nidle : 0, alive ? files : 0, calls, dropped);
    pthread_mutex_unlock(&lock);
    return len < 0 ? 0 : (size_t)len < size ? (size_t)len : size - 1;
}

int main(int argc, char **argv)
{
    const char *key_file = NULL;
    char path[PATH_MAX];
    struct key key;
    int port = DEFAULT_PORT, opt;
    dispatch_t *dpp;
    resmgr_attr_t rattr;
    thread_pool_attr_t pool;
    thread_pool_t *tpp;
    pthread_t keeper;

    while ((opt = getopt(argc, argv, "n:a:p:k:t:")) != -1) {
        if (opt == 'n') name = optarg;
        else if (opt == 'a') host = optarg;
        else if (opt == 'p') port = atoi(optarg);
        else if (opt == 'k') key_file = optarg;
        else if (opt == 't') patience = atoi(optarg);
    }
    if (!name || !host || !key_file || patience < 1) {
        fprintf(stderr, "usage: %s -n name -a address -k key-file [-p port] [-t seconds]\n"
                        "  -t  how long the other machine may stay silent before it counts as gone (3)\n", argv[0]);
        return 2;
    }
    if (keys_read(key_file, &key, 1) != 1 || !key.has_secret) {
        fprintf(stderr, "%s: %s must hold one key: its name and its secret\n", argv[0], key_file);
        return 2;
    }
    key_name = strdup(key.name);
    if (!(setup = link_setup(&key, 0))) { fprintf(stderr, "%s: can't set up TLS\n", argv[0]); return 1; }
    server.sin_family = AF_INET;
    server.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &server.sin_addr) != 1) {
        fprintf(stderr, "%s: bad address %s\n", argv[0], host);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    log_start("fwd", 0);

    if (!(dpp = dispatch_create())) { perror("dispatch_create"); return 1; }

    memset(&connect_funcs, 0, sizeof connect_funcs);
    connect_funcs.nfuncs = _RESMGR_CONNECT_NFUNCS;
    connect_funcs.open = fwd_open;
    connect_funcs.unlink = fwd_unlink;
    connect_funcs.rename = fwd_rename;
    connect_funcs.mknod = fwd_mknod;
    connect_funcs.readlink = fwd_readlink;
    connect_funcs.link = fwd_link;
    connect_funcs.unblock = fwd_unblock_path;

    memset(&io_funcs, 0, sizeof io_funcs);
    io_funcs.nfuncs = _RESMGR_IO_NFUNCS;
    io_funcs.read = fwd_read;
    io_funcs.write = fwd_write;
    io_funcs.close_ocb = fwd_close_ocb;
    io_funcs.stat = fwd_stat;
    io_funcs.notify = fwd_notify;
    io_funcs.devctl = fwd_devctl;
    io_funcs.unblock = fwd_unblock;
    io_funcs.pathconf = fwd_pathconf;
    io_funcs.lseek = fwd_lseek;
    io_funcs.chmod = fwd_chmod;
    io_funcs.chown = fwd_chown;
    io_funcs.utime = fwd_utime;
    io_funcs.lock = fwd_lock;
    io_funcs.space = fwd_space;
    io_funcs.msg = fwd_msg;
    io_funcs.sync = fwd_sync;
    io_funcs.acl = fwd_acl;
    io_funcs.mmap = fwd_mmap;
    io_funcs.read64 = (void *)fwd_any;
    io_funcs.write64 = (void *)fwd_any;
    io_funcs.utime64 = (void *)fwd_any;

    iofunc_attr_init(&mount_attr, S_IFDIR | 0755, NULL, NULL);
    iofunc_attr_init(&away_attr, S_IFDIR, NULL, NULL);
    iofunc_func_init(0, NULL, _RESMGR_IO_NFUNCS, &away_funcs);
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = 8192;

    snprintf(path, sizeof path, "/net/%s", name);
    if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, _RESMGR_FLAG_DIR, &connect_funcs, &io_funcs, &mount_attr) == -1) {
        perror("resmgr_attach");
        return 1;
    }

    if (message_attach(dpp, NULL, _IO_MAX + 1, USHRT_MAX, fwd_own, NULL) == -1) {
        perror("message_attach");
        return 1;
    }
    snprintf(path, sizeof path, "/dev/slashnet/%s", name);
    if (status_attach(dpp, path, status)) {
        perror(path);
        return 1;
    }
    /* The places are taken; the right to take places in the path space isn't needed again. */
    if (rights_give_up((const unsigned[]){ PROCMGR_AID_PATHSPACE }, 1)) { perror("giving up the right to attach paths"); return 1; }

    if (pthread_create(&keeper, NULL, stock, NULL)) { perror("pthread_create"); return 1; }
    /* Says in the log, now rather than at the first open, whether the other machine answers. */
    session_now();

    /* A call that waits on the other machine holds one thread here, so the pool grows with the waits. */
    memset(&pool, 0, sizeof pool);
    pool.handle = dpp;
    pool.context_alloc = dispatch_context_alloc;
    pool.block_func = dispatch_block;
    pool.unblock_func = dispatch_unblock;
    pool.handler_func = dispatch_handler;
    pool.context_free = dispatch_context_free;
    pool.lo_water = 2;
    pool.increment = 1;
    pool.hi_water = 8;
    pool.maximum = 256;
    if (!(tpp = thread_pool_create(&pool, POOL_FLAG_EXIT_SELF))) { perror("thread_pool_create"); return 1; }
    thread_pool_start(tpp);
    return 0;
}
