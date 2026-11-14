/*
 * The forwarder: a resource manager at /net/<name>. A program that opens /net/<name>/dev/ser1 gets
 * a file descriptor here; every io message it then sends (read, write, devctl, stat, lseek, ...)
 * is handed whole to the server on the other machine, and the server's answer is replied back.
 * No call is interpreted here, so a driver's own device-control commands pass through untouched.
 * Each message carries its caller's priority. Nothing else about the caller is sent: the other
 * machine decides what this machine's key may open and which user its calls run as.
 */
struct ocb;
#define RESMGR_OCB_T struct ocb
#define THREAD_POOL_PARAM_T dispatch_context_t

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/resmgr.h>
#include <sys/socket.h>

#include "keys.h"
#include "link.h"
#include "proto.h"
#include "rights.h"

#define SPARE   8
#define FLIGHTS 32

struct ocb {
    uint64_t token;
    pthread_mutex_t lock;
    struct link *primary;           /* the connection that keeps the remote file open */
    int primary_busy;
    struct link *spare[SPARE];      /* more connections attached to the same remote file */
    int nspare;
    uint32_t next_request;
    struct { int64_t rcvid; uint32_t request; } flight[FLIGHTS];
    iofunc_notify_t notify[3];
    pthread_mutex_t watch_lock;     /* one thread at a time starts or stops the watcher */
    pthread_t watcher;
    int watching;
    struct link *watch_link;
};

static struct sockaddr_in server;
static void *setup;
static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t io_funcs;
static iofunc_attr_t mount_attr;

/* A new connection to the other machine. NULL with errno EHOSTUNREACH when it can't be reached, EACCES when it won't take our key. */
static struct link *dial(void)
{
    int one = 1;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct link *l;

    if (s == -1 || connect(s, (struct sockaddr *)&server, sizeof server)) {
        if (s != -1) close(s);
        errno = EHOSTUNREACH;
        return NULL;
    }
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (!(l = link_open(setup, s, 0))) errno = EACCES;
    return l;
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

static struct link *attach(struct ocb *o)
{
    struct frame f = { .kind = F_ATTACH, .token = o->token };
    struct link *s = dial();

    if (!s) return NULL;
    if (exchange(s, &f, NULL, NULL) || f.error) { link_close(s); return NULL; }
    return s;
}

/* A connection nobody else is using: the first one, a spare, or a new one. */
static struct link *borrow(struct ocb *o)
{
    struct link *s = NULL;

    pthread_mutex_lock(&o->lock);
    if (!o->primary_busy) { o->primary_busy = 1; s = o->primary; }
    else if (o->nspare) s = o->spare[--o->nspare];
    pthread_mutex_unlock(&o->lock);
    return s ? s : attach(o);
}

static void give_back(struct ocb *o, struct link *s, int broken)
{
    pthread_mutex_lock(&o->lock);
    if (s == o->primary) o->primary_busy = 0;
    else if (!broken && o->nspare < SPARE) o->spare[o->nspare++] = s;
    else link_close(s);
    pthread_mutex_unlock(&o->lock);
}

static int remote_poll(struct ocb *o, struct link *s, short events, uint32_t timeout, short *revents)
{
    struct frame f = { .kind = F_POLL, .token = o->token, .arg = (uint32_t)events, .cap = timeout };

    if (exchange(s, &f, NULL, NULL)) return EIO;
    if (f.error) return (int)f.error;
    *revents = (short)f.status;
    return EOK;
}

static int fwd_open(resmgr_context_t *ctp, io_open_t *msg, RESMGR_HANDLE_T *handle, void *extra)
{
    struct frame f = { .kind = F_OPEN, .arg = msg->connect.ioflag, .mode = msg->connect.mode,
                       .len = msg->connect.path_len, .prio = (uint32_t)ctp->info.priority };
    struct ocb *o;

    (void)handle;
    (void)extra;
    if (msg->connect.extra_type != _IO_CONNECT_EXTRA_NONE) return ENOTSUP;
    if (!(o = calloc(1, sizeof *o))) return ENOMEM;
    pthread_mutex_init(&o->lock, NULL);
    pthread_mutex_init(&o->watch_lock, NULL);
    IOFUNC_NOTIFY_INIT(o->notify);

    if (!(o->primary = dial())) { int err = errno; free(o); return err; }
    if (exchange(o->primary, &f, msg->connect.path, NULL)) f.error = EIO;
    if (!f.error && resmgr_open_bind(ctp, o, NULL) == -1) f.error = (uint32_t)errno;
    if (f.error) { link_close(o->primary); free(o); return (int)f.error; }
    o->token = f.token;
    return EOK;
}

/* Hands one whole message to the other machine and replies with its answer. Frees msg. */
static int forward(resmgr_context_t *ctp, struct ocb *o, void *msg, size_t total)
{
    struct frame f = { .kind = F_MSG, .token = o->token, .cap = (uint32_t)ctp->info.dstmsglen,
                       .len = (uint32_t)total, .prio = (uint32_t)ctp->info.priority };
    void *reply = NULL;
    struct link *s;
    int slot = -1, i, failed;

    if (!(s = borrow(o))) { free(msg); return EHOSTUNREACH; }
    pthread_mutex_lock(&o->lock);
    f.request = ++o->next_request;
    for (i = 0; i < FLIGHTS; i++)
        if (!o->flight[i].rcvid) { o->flight[i].rcvid = ctp->rcvid; o->flight[i].request = f.request; slot = i; break; }
    pthread_mutex_unlock(&o->lock);

    failed = exchange(s, &f, msg, &reply);
    free(msg);

    pthread_mutex_lock(&o->lock);
    if (slot != -1) o->flight[slot].rcvid = 0;
    pthread_mutex_unlock(&o->lock);
    give_back(o, s, failed);

    if (failed) MsgError(ctp->rcvid, EIO);
    else if (f.error) MsgError(ctp->rcvid, (int)f.error);
    else MsgReply(ctp->rcvid, f.status, reply, f.len);
    free(reply);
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
    else if (!(msg = malloc(total))) err = ENOMEM;
    else if (MsgRead(ctp->rcvid, msg, total, 0) != (ssize_t)total) { free(msg); err = EFAULT; }
    else err = forward(ctp, o, msg, total);
    if (err != _RESMGR_NOREPLY) MsgError(ctp->rcvid, err);
    return 0;
}

/* The client gave up on a call that is still waiting on the other machine: interrupt it there. */
static int fwd_unblock(resmgr_context_t *ctp, io_pulse_t *msg, struct ocb *o)
{
    struct frame f = { .kind = F_CANCEL, .token = o->token };
    struct link *s;
    int i, found = 0;

    (void)msg;
    pthread_mutex_lock(&o->lock);
    for (i = 0; i < FLIGHTS; i++)
        if (o->flight[i].rcvid == ctp->rcvid) { f.request = o->flight[i].request; found = 1; break; }
    pthread_mutex_unlock(&o->lock);
    if (found && (s = dial())) {
        exchange(s, &f, NULL, NULL);
        link_close(s);
    }
    return _RESMGR_NOREPLY;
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

/* Waits on the other machine for what local clients are armed for, and wakes them when it happens. */
static void *watch(void *arg)
{
    struct ocb *o = arg;

    for (;;) {
        short events, revents = 0;
        int trig;

        pthread_mutex_lock(&o->lock);
        events = armed_events(o);
        pthread_mutex_unlock(&o->lock);
        if (!events) break;
        if (remote_poll(o, o->watch_link, events, FOREVER, &revents) != EOK) break;
        trig = conditions(revents);
        pthread_mutex_lock(&o->lock);
        if (trig & _NOTIFY_COND_INPUT) iofunc_notify_trigger(o->notify, 1, IOFUNC_NOTIFY_INPUT);
        if (trig & _NOTIFY_COND_OUTPUT) iofunc_notify_trigger(o->notify, 1, IOFUNC_NOTIFY_OUTPUT);
        if (trig & _NOTIFY_COND_OBAND) iofunc_notify_trigger(o->notify, 1, IOFUNC_NOTIFY_OBAND);
        pthread_mutex_unlock(&o->lock);
    }
    return NULL;
}

static void stop_watcher(struct ocb *o)
{
    if (!o->watching) return;
    shutdown(link_sock(o->watch_link), SHUT_RDWR);
    pthread_join(o->watcher, NULL);
    link_close(o->watch_link);
    o->watch_link = NULL;
    o->watching = 0;
}

/* select(), poll() and ionotify() arrive here. */
static int fwd_notify(resmgr_context_t *ctp, io_notify_t *msg, struct ocb *o)
{
    short revents = 0;
    struct link *s;
    int err, armed = 0, result;

    if (!(s = borrow(o))) return EHOSTUNREACH;
    err = remote_poll(o, s, POLLIN | POLLRDNORM | POLLOUT | POLLWRNORM | POLLPRI | POLLRDBAND, 0, &revents);
    give_back(o, s, err == EIO);
    if (err != EOK) return err;

    pthread_mutex_lock(&o->lock);
    result = iofunc_notify(ctp, msg, o->notify, conditions(revents), NULL, &armed);
    pthread_mutex_unlock(&o->lock);

    if (armed) {
        /* A new watcher each time: the one already waiting may be waiting for something else. */
        pthread_mutex_lock(&o->watch_lock);
        stop_watcher(o);
        if ((o->watch_link = attach(o))) {
            if (pthread_create(&o->watcher, NULL, watch, o) == 0) o->watching = 1;
            else { link_close(o->watch_link); o->watch_link = NULL; }
        }
        pthread_mutex_unlock(&o->watch_lock);
    }
    return result;
}

static int fwd_close_ocb(resmgr_context_t *ctp, void *reserved, struct ocb *o)
{
    (void)reserved;
    pthread_mutex_lock(&o->watch_lock);
    stop_watcher(o);
    pthread_mutex_unlock(&o->watch_lock);
    pthread_mutex_destroy(&o->watch_lock);
    pthread_mutex_lock(&o->lock);
    iofunc_notify_remove(ctp, o->notify);
    pthread_mutex_unlock(&o->lock);
    while (o->nspare) link_close(o->spare[--o->nspare]);
    link_close(o->primary);       /* the server closes the real file when this connection ends */
    pthread_mutex_destroy(&o->lock);
    free(o);
    return EOK;
}

#define RELAY(name, type) \
    static int fwd_##name(resmgr_context_t *ctp, type *msg, struct ocb *o) { return relay(ctp, msg, o); }

RELAY(read, io_read_t)
RELAY(write, io_write_t)
RELAY(stat, io_stat_t)
RELAY(devctl, io_devctl_t)
RELAY(pathconf, io_pathconf_t)
RELAY(lseek, io_lseek_t)
RELAY(chmod, io_chmod_t)
RELAY(chown, io_chown_t)
RELAY(utime, io_utime_t)
RELAY(lock, io_lock_t)
RELAY(space, io_space_t)
RELAY(msg, io_msg_t)
RELAY(sync, io_sync_t)

/* The 64-bit forms of read, write and utime carry the same kind of message; their types are checked on the machine. */
static int fwd_any(resmgr_context_t *ctp, void *msg, struct ocb *o) { return relay(ctp, msg, o); }

int main(int argc, char **argv)
{
    const char *name = NULL, *host = NULL, *key_file = NULL;
    char path[PATH_MAX];
    struct key key;
    int port = DEFAULT_PORT, opt;
    dispatch_t *dpp;
    resmgr_attr_t rattr;
    thread_pool_attr_t pool;
    thread_pool_t *tpp;

    while ((opt = getopt(argc, argv, "n:a:p:k:")) != -1) {
        if (opt == 'n') name = optarg;
        else if (opt == 'a') host = optarg;
        else if (opt == 'p') port = atoi(optarg);
        else if (opt == 'k') key_file = optarg;
    }
    if (!name || !host || !key_file) {
        fprintf(stderr, "usage: %s -n name -a address -k key-file [-p port]\n", argv[0]);
        return 2;
    }
    if (keys_read(key_file, &key, 1) != 1 || !key.has_secret) {
        fprintf(stderr, "%s: %s must hold one key: its name and its secret\n", argv[0], key_file);
        return 2;
    }
    if (!(setup = link_setup(&key, 0))) { fprintf(stderr, "%s: can't set up TLS\n", argv[0]); return 1; }
    server.sin_family = AF_INET;
    server.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &server.sin_addr) != 1) {
        fprintf(stderr, "%s: bad address %s\n", argv[0], host);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);

    if (!(dpp = dispatch_create())) { perror("dispatch_create"); return 1; }

    memset(&connect_funcs, 0, sizeof connect_funcs);
    connect_funcs.nfuncs = _RESMGR_CONNECT_NFUNCS;
    connect_funcs.open = fwd_open;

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
    io_funcs.read64 = (void *)fwd_any;
    io_funcs.write64 = (void *)fwd_any;
    io_funcs.utime64 = (void *)fwd_any;

    iofunc_attr_init(&mount_attr, S_IFDIR | 0755, NULL, NULL);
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
    /* The place under /net is taken; the right to take places in the path space isn't needed again. */
    if (rights_give_up((const unsigned[]){ PROCMGR_AID_PATHSPACE }, 1)) { perror("giving up the right to attach paths"); return 1; }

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
