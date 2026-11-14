/*
 * The server: runs on the machine that owns the devices. For each open file a forwarder asks for,
 * it holds a real file descriptor, and it replays every io message it is handed with MsgSend() on
 * that descriptor, so the real driver sees the same message the remote program sent.
 */
#include <errno.h>
#include <fcntl.h>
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
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/socket.h>

#include "proto.h"

#define MAX_PAYLOAD (16u << 20)
#define MAX_REPLY   (16u << 20)

struct handle {
    uint64_t token;
    int fd;
    int named;      /* fd came from name_open() */
    int refs;
    struct handle *next;
};

struct flight {
    uint64_t token;
    uint32_t request;
    pthread_t thread;
    struct flight *next;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct handle *handles;
static struct flight *flights;
static int verbose;
static int wait_prio;   /* 0: every call runs at this program's own priority */

static void on_cancel(int sig) { (void)sig; }

static struct handle *handle_new(int fd, int named)
{
    struct handle *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    int r = open("/dev/random", O_RDONLY);
    if (r == -1 || read(r, &h->token, sizeof h->token) != sizeof h->token) { if (r != -1) close(r); free(h); return NULL; }
    close(r);
    h->fd = fd;
    h->named = named;
    h->refs = 1;
    pthread_mutex_lock(&lock);
    h->next = handles;
    handles = h;
    pthread_mutex_unlock(&lock);
    return h;
}

static struct handle *handle_ref(uint64_t token)
{
    struct handle *h;
    pthread_mutex_lock(&lock);
    for (h = handles; h; h = h->next)
        if (h->token == token) { h->refs++; break; }
    pthread_mutex_unlock(&lock);
    return h;
}

static void handle_unref(struct handle *h)
{
    pthread_mutex_lock(&lock);
    if (--h->refs == 0) {
        struct handle **p;
        for (p = &handles; *p; p = &(*p)->next)
            if (*p == h) { *p = h->next; break; }
        if (h->named) name_close(h->fd); else close(h->fd);
        free(h);
    }
    pthread_mutex_unlock(&lock);
}

static void flight_add(struct flight *f, uint64_t token, uint32_t request)
{
    f->token = token;
    f->request = request;
    f->thread = pthread_self();
    pthread_mutex_lock(&lock);
    f->next = flights;
    flights = f;
    pthread_mutex_unlock(&lock);
}

static void flight_remove(struct flight *f)
{
    struct flight **p;
    pthread_mutex_lock(&lock);
    for (p = &flights; *p; p = &(*p)->next)
        if (*p == f) { *p = f->next; break; }
    pthread_mutex_unlock(&lock);
}

static void flight_cancel(uint64_t token, uint32_t request)
{
    struct flight *f;
    pthread_mutex_lock(&lock);
    for (f = flights; f; f = f->next)
        if (f->token == token && f->request == request) pthread_kill(f->thread, SIGUSR1);
    pthread_mutex_unlock(&lock);
}

#define NAMES "dev/name/local/"

static int do_open(const char *rel, uint32_t ioflag, uint32_t mode, int *named)
{
    char path[PATH_MAX + 2];
    unsigned access = ioflag & (_IO_FLAG_RD | _IO_FLAG_WR);
    int oflag = (int)(ioflag & ~(unsigned)O_ACCMODE);

    /* A service registered by name is reached with name_open(); open() on its path reaches only the name list. */
    *named = access && !strncmp(rel, NAMES, sizeof NAMES - 1) && rel[sizeof NAMES - 1];
    if (*named) return name_open(rel + sizeof NAMES - 1, 0);
    snprintf(path, sizeof path, "/%s", rel);
    /* stat() and friends open with no access at all; a read-only, non-blocking open stands in for that. */
    if (access == 0) oflag |= O_RDONLY | O_NONBLOCK;
    else oflag |= (int)access - 1;
    return open(path, oflag | O_CLOEXEC, (mode_t)mode);
}

/* Types outside the io range are a program's own messages; they go to the service untouched. */
static int is_io(const void *msg)
{
    uint16_t type = *(const uint16_t *)msg;
    return type >= _IO_BASE && type <= _IO_MAX;
}

static uint32_t reply_length(uint16_t type, long status, const void *reply, uint32_t cap)
{
    switch (type) {
    case _IO_READ:
#ifdef _IO_READ64
    case _IO_READ64:
#endif
        return status > 0 ? ((uint64_t)status < cap ? (uint32_t)status : cap) : 0;
    case _IO_WRITE:
#ifdef _IO_WRITE64
    case _IO_WRITE64:
#endif
        return 0;
    case _IO_DEVCTL: {
        const struct _io_devctl_reply *o = reply;
        uint64_t n = sizeof *o + (uint64_t)o->nbytes;
        if (cap < sizeof *o) return cap;
        return n < cap ? (uint32_t)n : cap;
    }
    default:
        return cap;
    }
}

static int reply_frame(int s, const struct frame *in, int64_t status, uint32_t error, const void *data, uint32_t len)
{
    struct frame out = { .kind = in->kind, .request = in->request, .status = status, .error = error,
                         .len = len, .token = in->token };
    if (writen(s, &out, sizeof out)) return -1;
    return len ? writen(s, data, len) : 0;
}

static void *serve(void *arg)
{
    int s = (int)(intptr_t)arg;
    struct handle *h = NULL;
    char *payload = NULL;

    for (;;) {
        struct frame f;

        free(payload);
        payload = NULL;
        if (wait_prio) pthread_setschedprio(pthread_self(), wait_prio);
        if (readn(s, &f, sizeof f) || f.len > MAX_PAYLOAD) break;
        /* From here on this thread works at the caller's priority, and the driver it calls inherits it. */
        if (wait_prio && f.prio) pthread_setschedprio(pthread_self(), (int)f.prio);
        if (f.len) {
            payload = malloc((size_t)f.len + 1);
            if (!payload || readn(s, payload, f.len)) break;
            payload[f.len] = 0;
        }

        if (f.kind == F_OPEN && !h) {
            int named, fd = do_open(payload ? payload : "", f.arg, f.mode, &named);
            int err = errno;
            if (fd != -1 && !(h = handle_new(fd, named))) { if (named) name_close(fd); else close(fd); fd = -1; err = ENOMEM; }
            if (verbose) fprintf(stderr, "open /%s ioflag %#x -> %s\n", payload ? payload : "", f.arg, fd == -1 ? strerror(err) : "ok");
            f.token = h ? h->token : 0;
            if (reply_frame(s, &f, 0, fd == -1 ? (uint32_t)err : 0, NULL, 0)) break;
        } else if (f.kind == F_ATTACH && !h) {
            h = handle_ref(f.token);
            if (reply_frame(s, &f, 0, h ? 0 : EBADF, NULL, 0)) break;
        } else if (f.kind == F_CANCEL) {
            flight_cancel(f.token, f.request);
            if (reply_frame(s, &f, 0, 0, NULL, 0)) break;
        } else if (f.kind == F_MSG && h && f.len >= sizeof(uint16_t) &&
                   (!is_io(payload) || f.len >= sizeof(struct _io_combine))) {
            struct _io_combine *hdr = (struct _io_combine *)payload;
            uint16_t type = hdr->type;
            uint32_t cap = f.cap < MAX_REPLY ? f.cap : MAX_REPLY;
            void *reply = calloc(1, (size_t)cap + 1);
            struct flight fl;
            long status;
            int err;

            if (!reply) { if (reply_frame(s, &f, 0, ENOMEM, NULL, 0)) break; continue; }
            if (is_io(payload)) hdr->combine_len &= (uint16_t)~_IO_COMBINE_FLAG;
            /* A read may not ask the driver for more than the reply buffer we hold. */
            if (type == _IO_READ && f.len >= sizeof(struct _io_read) && ((struct _io_read *)payload)->nbytes > cap)
                ((struct _io_read *)payload)->nbytes = cap;
            flight_add(&fl, h->token, f.request);
            status = MsgSend(h->fd, payload, f.len, reply, cap);
            err = errno;
            flight_remove(&fl);
            if (verbose) fprintf(stderr, "msg type %#x len %u cap %u prio %u -> %ld%s%s\n", type, f.len, cap, f.prio, status,
                                 status == -1 ? " " : "", status == -1 ? strerror(err) : "");
            if (status == -1) err = reply_frame(s, &f, 0, (uint32_t)err, NULL, 0);
            else err = reply_frame(s, &f, status, 0, reply, reply_length(type, status, reply, cap));
            free(reply);
            if (err) break;
        } else if (f.kind == F_POLL && h) {
            struct pollfd p[2] = { { .fd = h->fd, .events = (short)f.arg }, { .fd = s, .events = POLLIN } };
            struct flight fl;
            int r, err;

            flight_add(&fl, h->token, f.request);
            r = poll(p, 2, f.cap == FOREVER ? -1 : (int)f.cap);
            err = errno;
            flight_remove(&fl);
            if (r > 0 && p[1].revents && !p[0].revents) break;   /* the forwarder hung up while we waited */
            if (reply_frame(s, &f, r > 0 ? p[0].revents : 0, r < 0 ? (uint32_t)err : 0, NULL, 0)) break;
        } else {
            if (reply_frame(s, &f, 0, EINVAL, NULL, 0)) break;
        }
    }

    free(payload);
    if (h) handle_unref(h);
    close(s);
    return NULL;
}

int main(int argc, char **argv)
{
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons(FWD_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    struct sigaction sa = { .sa_handler = on_cancel };
    int one = 1, opt, ls;

    while ((opt = getopt(argc, argv, "p:vc:")) != -1) {
        if (opt == 'p') addr.sin_port = htons((uint16_t)atoi(optarg));
        else if (opt == 'v') verbose = 1;
        else if (opt == 'c') wait_prio = atoi(optarg);
        else { fprintf(stderr, "usage: %s [-p port] [-v] [-c priority]\n", argv[0]); return 2; }
    }
    /* -c: carry each caller's priority. Threads wait for work at the given priority, so a low-priority
       caller's last message never delays noticing a high-priority one, and new threads start at it. */
    if (wait_prio && pthread_setschedprio(pthread_self(), wait_prio)) { perror("priority"); return 1; }

    sigaction(SIGUSR1, &sa, NULL);   /* no SA_RESTART: a cancelled MsgSend must come back with EINTR */
    signal(SIGPIPE, SIG_IGN);

    ls = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (ls == -1 || bind(ls, (struct sockaddr *)&addr, sizeof addr) || listen(ls, 64)) {
        perror("listen");
        return 1;
    }

    for (;;) {
        pthread_attr_t attr;
        pthread_t t;
        int s = accept(ls, NULL, NULL);

        if (s == -1) { if (errno == EINTR) continue; perror("accept"); return 1; }
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &attr, serve, (void *)(intptr_t)s)) close(s);
        pthread_attr_destroy(&attr);
    }
}
