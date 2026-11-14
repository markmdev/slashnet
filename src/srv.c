/*
 * The server: runs on the machine that owns the devices, and decides everything about access.
 *
 * It reads the keys file and starts one process for each key. That process takes the key's one user,
 * gives up the right to become anyone else, listens on the key's port, and lets in only connections
 * that prove they hold the key (TLS with a pre-shared key). For each file a forwarder opens, it checks
 * the path against the key's list, holds a real file descriptor, and replays every message it is handed
 * with MsgSend() on that descriptor, at the caller's priority, so the real driver sees the same message
 * the remote program sent. Nothing the other machine says about who is calling is used.
 */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <libgen.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <devctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/socket.h>
#include <sys/wait.h>

#include "keys.h"
#include "link.h"
#include "proto.h"
#include "rights.h"

#define MAX_KEYS    16
#define MAX_PAYLOAD (16u << 20)
#define MAX_REPLY   (16u << 20)

struct handle {
    uint64_t token;
    int fd;
    int named;      /* fd came from name_open() */
    int write;      /* the key's rule for this path allows writing */
    int refs;
    struct handle *next;
};

struct flight {
    uint64_t token;
    uint32_t request;
    pthread_t thread;
    struct flight *next;
};

struct conn {
    int sock;
    struct sockaddr_in from;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct handle *handles;
static struct flight *flights;
static const struct key *key;   /* the one key this process serves */
static void *setup;
static int verbose;
static int wait_prio;           /* 0: every call runs at this program's own priority */

static void on_cancel(int sig) { (void)sig; }

/* One line to the log in one write, so lines from the keys' processes don't run into each other. */
static void say(const char *format, ...)
{
    char line[PATH_MAX + 256];
    va_list args;
    int n;

    va_start(args, format);
    n = vsnprintf(line, sizeof line - 1, format, args);
    va_end(args);
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n++] = '\n';
    if (write(STDERR_FILENO, line, (size_t)n) == -1) return;
}

static struct handle *handle_new(int fd, int named, int write)
{
    struct handle *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    int r = open("/dev/random", O_RDONLY);
    if (r == -1 || read(r, &h->token, sizeof h->token) != sizeof h->token) { if (r != -1) close(r); free(h); return NULL; }
    close(r);
    h->fd = fd;
    h->named = named;
    h->write = write;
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

/*
 * The path as the key's list sees it: absolute, with every link and ".." followed. A last part that doesn't exist yet
 * (a file about to be created) or that only its own driver understands is kept as written, under its real folder.
 */
static int real_path(const char *rel, char *out)
{
    char path[PATH_MAX + 2], folder[PATH_MAX + 2], name[PATH_MAX + 2], real[PATH_MAX + 1];

    snprintf(path, sizeof path, "/%s", rel);
    if (realpath(path, out)) return 0;
    if (errno != ENOENT) return -1;
    strcpy(folder, path);
    strcpy(name, path);
    if (!strcmp(basename(name), "..") || !realpath(dirname(folder), real)) return -1;
    strcpy(name, path);
    if (strlen(real) + strlen(basename(name)) + 1 > PATH_MAX) { errno = ENAMETOOLONG; return -1; }
    strcpy(out, strcmp(real, "/") ? real : "");
    strcat(out, "/");
    strcat(out, basename(name));
    return 0;
}

#define NAMES "/dev/name/local/"

/* Opens what the forwarder asked for, if the key's list covers it with the access asked for. */
static int do_open(const char *rel, uint32_t ioflag, uint32_t mode, int *named, int *write, char *path)
{
    unsigned access = ioflag & (_IO_FLAG_RD | _IO_FLAG_WR);
    int oflag = (int)(ioflag & ~(unsigned)O_ACCMODE);
    int changes = (access & _IO_FLAG_WR) || (ioflag & (O_CREAT | O_TRUNC | O_APPEND));
    const struct rule *rule;

    *named = 0;
    if (real_path(rel, path)) return -1;
    if (!(rule = key_rule(key, path)) || (changes && !rule->write)) { errno = EACCES; return -1; }
    *write = rule->write;
    /* A service registered by name is reached with name_open(); open() on its path reaches only the name list. */
    if (access && !strncmp(path, NAMES, sizeof NAMES - 1) && path[sizeof NAMES - 1]) {
        *named = 1;
        return name_open(path + sizeof NAMES - 1, 0);
    }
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

/* What a file opened under a read-only rule may be sent: messages that only bring data back. */
static int only_reads(const void *msg, uint32_t len)
{
    switch (*(const uint16_t *)msg) {
    case _IO_READ:
#ifdef _IO_READ64
    case _IO_READ64:
#endif
    case _IO_STAT:
    case _IO_LSEEK:
    case _IO_PATHCONF:
        return 1;
    case _IO_DEVCTL:
        /* A device-control call that takes nothing in and only hands data out, like reading a port's settings. */
        return len >= sizeof(struct _io_devctl) && (((const struct _io_devctl *)msg)->dcmd & _POSIX_DEVDIR_TOFROM) == _POSIX_DEVDIR_FROM;
    default:
        return 0;
    }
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

static int reply_frame(struct link *s, const struct frame *in, int64_t status, uint32_t error, const void *data, uint32_t len)
{
    struct frame out = { .kind = in->kind, .request = in->request, .status = status, .error = error,
                         .len = len, .token = in->token };
    if (link_write(s, &out, sizeof out)) return -1;
    return len ? link_write(s, data, len) : 0;
}

static void *serve(void *arg)
{
    struct conn *c = arg;
    struct link *s = link_open(setup, c->sock, 1);
    struct handle *h = NULL;
    char *payload = NULL;

    if (!s) {
        char from[INET_ADDRSTRLEN];
        say("%s: turned away %s: it doesn't hold this key", key->name, inet_ntop(AF_INET, &c->from.sin_addr, from, sizeof from));
        free(c);
        return NULL;
    }
    free(c);

    for (;;) {
        struct frame f;

        free(payload);
        payload = NULL;
        if (wait_prio) pthread_setschedprio(pthread_self(), wait_prio);
        if (link_read(s, &f, sizeof f) || f.len > MAX_PAYLOAD) break;
        /* From here on this thread works at the caller's priority, never above the one it waits at, and the driver it calls inherits it. */
        if (wait_prio && f.prio) pthread_setschedprio(pthread_self(), (int)f.prio < wait_prio ? (int)f.prio : wait_prio);
        if (f.len) {
            payload = malloc((size_t)f.len + 1);
            if (!payload || link_read(s, payload, f.len)) break;
            payload[f.len] = 0;
        }

        if (f.kind == F_OPEN && !h) {
            char path[PATH_MAX + 1] = "";
            int named, write = 0, fd = do_open(payload ? payload : "", f.arg, f.mode, &named, &write, path);
            int err = errno;
            if (fd != -1 && !(h = handle_new(fd, named, write))) { if (named) name_close(fd); else close(fd); fd = -1; err = ENOMEM; }
            if (verbose) say("%s: open %s ioflag %#x -> %s", key->name, path[0] ? path : payload ? payload : "", f.arg, fd == -1 ? strerror(err) : "ok");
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
            void *reply;
            struct flight fl;
            long status;
            int err;

            if (!h->write && !only_reads(payload, f.len)) {
                if (verbose) say("%s: msg type %#x refused: this path is read-only for the key", key->name, type);
                if (reply_frame(s, &f, 0, EACCES, NULL, 0)) break;
                continue;
            }
            if (!(reply = calloc(1, (size_t)cap + 1))) { if (reply_frame(s, &f, 0, ENOMEM, NULL, 0)) break; continue; }
            if (is_io(payload)) hdr->combine_len &= (uint16_t)~_IO_COMBINE_FLAG;
            /* A read may not ask the driver for more than the reply buffer we hold. */
            if (type == _IO_READ && f.len >= sizeof(struct _io_read) && ((struct _io_read *)payload)->nbytes > cap)
                ((struct _io_read *)payload)->nbytes = cap;
            flight_add(&fl, h->token, f.request);
            status = MsgSend(h->fd, payload, f.len, reply, cap);
            err = errno;
            flight_remove(&fl);
            if (verbose) say("%s: msg type %#x len %u cap %u prio %u -> %ld%s%s", key->name, type, f.len, cap, f.prio, status,
                                 status == -1 ? " " : "", status == -1 ? strerror(err) : "");
            if (status == -1) err = reply_frame(s, &f, 0, (uint32_t)err, NULL, 0);
            else err = reply_frame(s, &f, status, 0, reply, reply_length(type, status, reply, cap));
            free(reply);
            if (err) break;
        } else if (f.kind == F_POLL && h) {
            struct pollfd p[2] = { { .fd = h->fd, .events = (short)f.arg }, { .fd = link_sock(s), .events = POLLIN } };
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
    link_close(s);
    return NULL;
}

static const unsigned CHANGE_USER[] = { PROCMGR_AID_SETUID, PROCMGR_AID_SETGID };

/* Becomes the key's user for good: after this the process can't become anyone else. */
static int become(const struct key *k)
{
    if ((k->uid != getuid() || k->gid != getgid()) && (initgroups(k->user, k->gid) || setgid(k->gid) || setuid(k->uid))) return -1;
    return rights_give_up(CHANGE_USER, 2);
}

/* The whole life of one key's process. */
static int serve_key(const struct key *k)
{
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons((uint16_t)k->port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    struct sigaction sa = { .sa_handler = on_cancel };
    int one = 1, ls;

    key = k;
    if (become(k)) { say("%s: can't become user %s: %s", k->name, k->user, strerror(errno)); return 1; }
    if (!(setup = link_setup(k, 1))) { say("%s: can't set up TLS", k->name); return 1; }
    /* Threads wait for work at the carry priority, so a low-priority caller's last message never delays noticing a high-priority one. */
    if (wait_prio && pthread_setschedprio(pthread_self(), wait_prio)) { say("%s: can't wait at priority %d: %s", k->name, wait_prio, strerror(errno)); return 1; }

    sigaction(SIGUSR1, &sa, NULL);   /* no SA_RESTART: a cancelled MsgSend must come back with EINTR */
    signal(SIGPIPE, SIG_IGN);

    ls = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (ls == -1 || bind(ls, (struct sockaddr *)&addr, sizeof addr) || listen(ls, 64)) {
        say("%s: can't listen on port %d: %s", k->name, k->port, strerror(errno));
        return 1;
    }
    if (verbose) say("%s: serving on port %d as user %s, %d paths listed", k->name, k->port, k->user, k->nrules);

    for (;;) {
        struct conn *c = calloc(1, sizeof *c);
        socklen_t len = sizeof c->from;
        pthread_attr_t attr;
        pthread_t t;

        if (!c) return 1;
        if ((c->sock = accept(ls, (struct sockaddr *)&c->from, &len)) == -1) {
            free(c);
            if (errno == EINTR) continue;
            say("%s: accept: %s", k->name, strerror(errno));
            return 1;
        }
        setsockopt(c->sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &attr, serve, c)) { close(c->sock); free(c); }
        pthread_attr_destroy(&attr);
    }
}

int main(int argc, char **argv)
{
    static struct key keys[MAX_KEYS];
    const char *file = KEYS_FILE;
    pid_t pids[MAX_KEYS];
    int opt, n, i, status;

    while ((opt = getopt(argc, argv, "f:c:vK:")) != -1) {
        if (opt == 'f') file = optarg;
        else if (opt == 'c') wait_prio = atoi(optarg);
        else if (opt == 'v') verbose = 1;
        else if (opt == 'K') return key_make(optarg) ? 1 : 0;
        else {
            fprintf(stderr, "usage: %s [-f keys-file] [-c priority] [-v]\n       %s -K name    make a key\n", argv[0], argv[0]);
            return 2;
        }
    }

    if ((n = keys_read(file, keys, MAX_KEYS)) < 1) {
        if (n == 0) fprintf(stderr, "%s: no keys in %s\n", argv[0], file);
        return 2;
    }
    for (i = 0; i < n; i++) {
        const struct key *k = &keys[i];
        if (!k->has_secret || !k->port || !k->user[0]) {
            fprintf(stderr, "%s: key %s needs a secret, a port and a user\n", file, k->name);
            return 2;
        }
    }

    /* One process for each key, so no process ever holds another key's secret or another key's user. */
    for (i = 0; i < n; i++) {
        if ((pids[i] = fork()) == -1) { perror("fork"); return 1; }
        if (pids[i] == 0) {
            const struct key mine = keys[i];
            memset(keys, 0, sizeof keys);
            return serve_key(&mine);
        }
    }
    memset(keys, 0, sizeof keys);
    if (rights_give_up(CHANGE_USER, 2)) { perror("giving up the right to change user"); return 1; }

    /* If a key's process ends, the rest are stopped too: whoever starts this program sees it fail and starts it again whole. */
    wait(&status);
    for (i = 0; i < n; i++) kill(pids[i], SIGTERM);
    return 1;
}
