/*
 * The server: runs on the machine that owns the devices, and decides everything about access.
 *
 * It reads the keys file and starts one process for each key. That process takes the key's one user,
 * gives up the right to become anyone else, listens on the key's port, and lets in only connections
 * that prove they hold the key (TLS with a pre-shared key). For each file a forwarder opens, it checks
 * the path against the key's list, holds a real file descriptor, and replays every message it is handed
 * with MsgSend() on that descriptor, at the caller's priority, so the real driver sees the same message
 * the remote program sent. Nothing the other machine says about who is calling is used.
 *
 * A forwarder's files live in its session. When the forwarder goes away or its machine stops answering,
 * the session ends and every file in it is closed here.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <share.h>
#include <signal.h>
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
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "keys.h"
#include "link.h"
#include "log.h"
#include "proto.h"
#include "rights.h"
#include "status.h"

#define STATUS_FILE "/dev/slashnet/serving"

#define MAX_KEYS    16
#define MAX_PAYLOAD (16u << 20)
#define MAX_REPLY   (16u << 20)
#define HANDSHAKE_SECONDS 5

/*
 * The C library's own way to send a connect message, which open(), stat() and lstat() are made of. It is not in
 * the public headers; it is used here because open() can't ask for a file with no access at all (what stat() of
 * a file its user may not read needs) or for a symbolic link itself (what lstat() needs).
 */
extern int _connect(int base, const char *path, mode_t mode, unsigned oflag, unsigned sflag, unsigned subtype,
                    int testcancel, unsigned access, unsigned file_type, unsigned extra_type, unsigned extra_len,
                    const void *extra, unsigned response_len, void *response, int *status);

struct handle {
    uint64_t token;
    int fd;
    int named;              /* fd came from name_open() */
    int write;              /* the key's rule for this path allows writing */
    int above;              /* a folder above the key's listed paths: it shows only the names that lead to them */
    int stat_only;          /* stat is all it may be sent: such a folder, or a name opened as itself the way lstat() does */
    int refs;
    char *folder;           /* its path, when it is a folder */
    pthread_mutex_t listing;
    DIR *dir;
    struct dirent *held;    /* an entry read from the folder that didn't fit in the last answer */
    long made;              /* entries read from the folder so far */
    long handed;            /* entries handed out so far */
    struct handle *next;
};

struct member {
    int sock;
    struct member *next;
};

#define LATE 16

struct session {
    uint64_t id;
    struct handle *handles;
    struct member *members; /* its connections that carry requests */
    struct { uint64_t token; uint32_t request; } late[LATE];    /* cancels that came before their request began */
    unsigned nlate;
    int ended;
    int refs;
    struct session *next;
};

struct flight {
    const struct session *session;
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
static struct session *sessions;
static struct flight *flights;
static const struct key *key;   /* the one key this process serves */
static void *setup;
static int wait_prio;           /* 0: every call runs at this program's own priority */
#define ANSWER_END 1024         /* bytes; see reply_frame() */

/* The priority a frame's work runs at: its caller's, never above the one this server was told to carry. A frame that
   names none gets the lowest. */
static int carried(uint32_t prio)
{
    return prio < 1 ? 1 : prio > (uint32_t)wait_prio ? wait_prio : (int)prio;
}

/* What the status file shows for one key. Shared between the key's process, which counts, and the first process, which shows it. */
struct tally {
    _Atomic unsigned machines, connections, files;
    _Atomic unsigned long calls, refused;
};
static struct tally *tally;

static void on_cancel(int sig) { (void)sig; }

/*
 * A signal that reaches a thread before it has begun to wait in a driver is lost, so a request is interrupted again
 * and again until it is gone, for this many tries.
 */
#define INTERRUPT_TRIES    1000
#define INTERRUPT_EVERY_US 5000

static int random_token(uint64_t *token)
{
    int r = open("/dev/random", O_RDONLY);
    int ok = r != -1 && read(r, token, sizeof *token) == sizeof *token;

    if (r != -1) close(r);
    return ok ? 0 : -1;
}

static void handle_unref(struct handle *h)
{
    pthread_mutex_lock(&lock);
    if (--h->refs) { pthread_mutex_unlock(&lock); return; }
    pthread_mutex_unlock(&lock);
    tally->files--;
    if (h->dir) closedir(h->dir);
    if (h->named) name_close(h->fd); else close(h->fd);
    pthread_mutex_destroy(&h->listing);
    free(h->held);
    free(h->folder);
    free(h);
}

/* A session's open file, by its token. With take, the file leaves the session: its close. */
static struct handle *handle_ref(struct session *n, uint64_t token, int take)
{
    struct handle **p, *h = NULL;

    pthread_mutex_lock(&lock);
    for (p = &n->handles; *p; p = &(*p)->next)
        if ((*p)->token == token) {
            h = *p;
            if (take) *p = h->next; else h->refs++;
            break;
        }
    pthread_mutex_unlock(&lock);
    return h;
}

static void session_unref(struct session *n)
{
    pthread_mutex_lock(&lock);
    if (--n->refs) n = NULL;
    pthread_mutex_unlock(&lock);
    free(n);
}

/* The connection joins the session token names, if that session still stands. */
static struct session *session_join(uint64_t token, struct member *me)
{
    struct session *n;

    pthread_mutex_lock(&lock);
    for (n = sessions; n; n = n->next)
        if (n->id == token) {
            n->refs++;
            me->next = n->members;
            n->members = me;
            break;
        }
    pthread_mutex_unlock(&lock);
    return n;
}

static void session_leave(struct session *n, struct member *me)
{
    struct member **p;

    pthread_mutex_lock(&lock);
    for (p = &n->members; *p; p = &(*p)->next)
        if (*p == me) { *p = me->next; break; }
    pthread_mutex_unlock(&lock);
    session_unref(n);
}

/* Closes everything the session held and stops what it had running. Returns how many files were open. */
static int session_end(struct session *n)
{
    struct session **p;
    struct handle *open_files;
    struct member *m;
    struct flight *f;
    int count = 0, tries, busy;

    pthread_mutex_lock(&lock);
    for (p = &sessions; *p; p = &(*p)->next)
        if (*p == n) { *p = n->next; break; }
    n->ended = 1;
    open_files = n->handles;
    n->handles = NULL;
    for (m = n->members; m; m = m->next) shutdown(m->sock, SHUT_RDWR);
    pthread_mutex_unlock(&lock);
    /* Whatever the session still has waiting in a driver is interrupted, so that its files can close. */
    for (tries = 0, busy = 1; busy && tries < INTERRUPT_TRIES; tries++) {
        busy = 0;
        pthread_mutex_lock(&lock);
        for (f = flights; f; f = f->next)
            if (f->session == n) { pthread_kill(f->thread, SIGUSR1); busy = 1; }
        pthread_mutex_unlock(&lock);
        if (busy) usleep(INTERRUPT_EVERY_US);
    }
    while (open_files) {
        struct handle *h = open_files;
        open_files = h->next;
        handle_unref(h);
        count++;
    }
    session_unref(n);
    return count;
}

/* Notes that this thread is about to wait for a request. Returns 1 when the request was cancelled before it began. */
static int flight_add(struct flight *f, struct session *n, uint64_t token, uint32_t request)
{
    int i, cancelled = 0;

    f->session = n;
    f->token = token;
    f->request = request;
    f->thread = pthread_self();
    pthread_mutex_lock(&lock);
    for (i = 0; i < LATE; i++)
        if (n->late[i].request == request && n->late[i].token == token && request) { n->late[i].request = 0; cancelled = 1; }
    if (!cancelled) {
        f->next = flights;
        flights = f;
    }
    pthread_mutex_unlock(&lock);
    return cancelled;
}

static void flight_remove(struct flight *f)
{
    struct flight **p;
    pthread_mutex_lock(&lock);
    for (p = &flights; *p; p = &(*p)->next)
        if (*p == f) { *p = f->next; break; }
    pthread_mutex_unlock(&lock);
}

static void flight_cancel(struct session *n, uint64_t token, uint32_t request)
{
    struct flight *f;
    int tries, found = 1;

    for (tries = 0; found && tries < INTERRUPT_TRIES; tries++) {
        found = 0;
        pthread_mutex_lock(&lock);
        for (f = flights; f; f = f->next)
            if (f->session == n && f->token == token && f->request == request) { pthread_kill(f->thread, SIGUSR1); found = 1; }
        if (!found && !tries) {
            n->late[n->nlate % LATE].token = token;
            n->late[n->nlate++ % LATE].request = request;
        }
        pthread_mutex_unlock(&lock);
        if (found) usleep(INTERRUPT_EVERY_US);
    }
}

/* The key may know of this path: it is listed, below a listed path, or a folder above one. */
static int visible(const char *path)
{
    char name[PATH_MAX + 1];
    return key_rule(key, path) || key_leads(key, path, 0, name);
}

/*
 * The path as the key's list sees it: absolute, with every "..", and every link, followed. With follow 0 a link
 * in the last place is kept: the request is about the name itself, as unlink's and lstat's are.
 *
 * It is walked one name at a time, and the walk stops with EACCES at the first name the key may not know of, before
 * anything is asked about it. So the answer for a path outside the list never depends on what is there, by whatever
 * way round the path gets to it. Nothing here asks whether a name exists: the call made on the result says so.
 */
static int real_path(const char *rel, char *out, int follow)
{
    char rest[PATH_MAX + 1], next[2 * PATH_MAX + 2], text[PATH_MAX + 1];
    char *part = rest, *end, *slash;
    int hops = 0;
    ssize_t n;
    size_t len;

    if (strlen(rel) > PATH_MAX) { errno = ENAMETOOLONG; return -1; }
    strcpy(rest, rel);
    strcpy(out, "/");
    for (;; part = end) {
        part += strspn(part, "/");
        if (!*part) return 0;
        len = strcspn(part, "/");
        end = part + len;
        if (len == 1 && part[0] == '.') continue;
        if (len == 2 && part[0] == '.' && part[1] == '.') {
            *(slash = strrchr(out, '/')) = 0;
            if (slash == out) strcpy(out, "/");
            continue;
        }
        if (strlen(out) + len + 1 > PATH_MAX) { errno = ENAMETOOLONG; return -1; }
        if (out[1]) strcat(out, "/");
        strncat(out, part, len);
        if (!visible(out)) { errno = EACCES; return -1; }
        if ((!follow && !end[strspn(end, "/")]) || (n = readlink(out, text, PATH_MAX)) == -1) continue;
        /* A link: what it says takes its place, from the top when it starts there, and the walk goes on through it. */
        text[n] = 0;
        if (++hops > 8) { errno = ELOOP; return -1; }
        if (snprintf(next, sizeof next, "%s/%s", text, end) > PATH_MAX) { errno = ENAMETOOLONG; return -1; }
        *(slash = strrchr(out, '/')) = 0;
        if (text[0] == '/' || slash == out) strcpy(out, "/");
        strcpy(rest, next);
        end = rest;
    }
}

/*
 * The folder a path is in, opened so that no part of the path can have become a link since it was checked, and the
 * path's last name. Calls made on the name inside that folder can't land anywhere else. Returns -1 with errno.
 */
static int folder_of(const char *path, const char **name)
{
    char folder[PATH_MAX + 1];
    const char *slash = strrchr(path, '/');

    *name = slash + 1;
    snprintf(folder, sizeof folder, "%.*s", slash == path ? 1 : (int)(slash - path), path);
    return open(folder, O_RDONLY | O_DIRECTORY | O_NOSYMLINK | O_CLOEXEC);
}

#define NAMES "/dev/name/local/"

/*
 * Opens what the forwarder asked for, if the key's list covers it with the access asked for. Returns an errno.
 * The path is opened with O_NOSYMLINK: it was checked with every link followed, and if a part of it has become a
 * link since, the open fails instead of landing somewhere that was never checked.
 */
static int open_file(struct session *n, const struct frame *f, const char *path, int follow, uint64_t *token)
{
    const struct rule *rule = key_rule(key, path);
    unsigned access = f->arg & _IO_FLAG_MASK;
    unsigned oflag = (f->arg & ~(unsigned)O_ACCMODE) | O_NOCTTY | O_NOSYMLINK;
    int changes = (access & _IO_FLAG_WR) || (f->arg & (O_CREAT | O_TRUNC | O_APPEND));
    char name[PATH_MAX + 1];
    struct handle *h;
    struct stat st;

    if (!(h = calloc(1, sizeof *h)) || random_token(&h->token)) { free(h); return ENOMEM; }
    if (rule) h->write = rule->write;
    else if (key_leads(key, path, 0, name)) h->above = h->stat_only = 1;    /* it can be looked at and listed, not read */
    else { free(h); return EACCES; }
    if (changes && !h->write) { free(h); return EACCES; }
    if (!follow) h->stat_only = 1;
    if (h->stat_only) access = 0;
    /*
     * Opened to be run: the program's pages will be read here for the other machine's memory manager, so the file is
     * opened to read, once this key's user is seen to be allowed to run it.
     */
    if (access & _IO_FLAG_EX) {
        if (eaccess(path, X_OK)) { int err = errno; free(h); return err; }
        access = _IO_FLAG_RD;
    }

    /* A service registered by name is reached with name_open(); open() on its path reaches only the name list. */
    if (access && !strncmp(path, NAMES, sizeof NAMES - 1) && path[sizeof NAMES - 1]) {
        h->named = 1;
        h->fd = name_open(path + sizeof NAMES - 1, 0);
    } else {
        /* With no access asked for, as stat() and its relatives ask, the file's driver checks no permission to read it. */
        h->fd = _connect(0, path, (mode_t)f->mode, oflag | (access ? access - 1 : 0), h->write && f->sflag ? f->sflag : SH_DENYNO,
                         access ? _IO_CONNECT_OPEN : _IO_CONNECT_COMBINE, 0, access, f->file_type, 0, 0, NULL, 0, NULL, NULL);
    }
    if (h->fd == -1) { int err = errno; free(h); return err; }
    if (!h->named && follow && fstat(h->fd, &st) == 0 && S_ISDIR(st.st_mode)) h->folder = strdup(path);
    tally->files++;
    pthread_mutex_init(&h->listing, NULL);
    *token = h->token;
    pthread_mutex_lock(&lock);
    if (!n->ended) {
        h->refs = 1;
        h->next = n->handles;
        n->handles = h;
    }
    pthread_mutex_unlock(&lock);
    if (!h->refs) { h->refs = 1; handle_unref(h); return ESTALE; }
    return EOK;
}

/* A request on a path. Returns an errno; an open gives *token, reading a link gives *out. */
static int do_path(struct session *n, const struct frame *f, const char *rel, const char *with, uint64_t *token, char **out, uint32_t *out_len)
{
    int opens = f->subtype == _IO_CONNECT_OPEN || f->subtype == _IO_CONNECT_COMBINE || f->subtype == _IO_CONNECT_COMBINE_CLOSE;
    int follow = opens && !S_ISLNK(f->mode);
    char path[PATH_MAX + 1], other[PATH_MAX + 1], inside[PATH_MAX + 1];
    const struct rule *rule, *other_rule;
    const char *name, *other_name;
    struct stat is;
    int folder, other_folder, r, err;
    ssize_t len;

    if (real_path(rel, path, follow)) return errno;
    if (opens) return open_file(n, f, path, follow, token);
    if (!(rule = key_rule(key, path))) {
        /*
         * A folder above the listed paths is there for the key to see. Making it again, or reading it as a link, fails
         * the way it does for any folder that exists, which is what mkdir -p and realpath count on as they go down a path.
         */
        if (key_leads(key, path, 0, inside) && !lstat(path, &is) && S_ISDIR(is.st_mode)) {
            if (f->subtype == _IO_CONNECT_MKNOD) return EEXIST;
            if (f->subtype == _IO_CONNECT_READLINK) return EINVAL;
        }
        return EACCES;
    }
    /* Everything but reading a link changes what is there. */
    if (f->subtype != _IO_CONNECT_READLINK && !rule->write) return EACCES;
    /* The top folder is in no folder, and is never handed to a call that removes or moves: it is there, it is no link, and it stays. */
    if (!path[1]) return f->subtype == _IO_CONNECT_MKNOD ? EEXIST : f->subtype == _IO_CONNECT_READLINK ? EINVAL : EBUSY;
    if ((folder = folder_of(path, &name)) == -1) return errno;

    switch (f->subtype) {
    case _IO_CONNECT_READLINK:
        if (!(*out = malloc(PATH_MAX))) { r = -1; errno = ENOMEM; break; }
        if ((len = readlinkat(folder, name, *out, f->cap < PATH_MAX ? f->cap : PATH_MAX)) != -1) *out_len = (uint32_t)len;
        r = len == -1 ? -1 : 0;
        break;
    case _IO_CONNECT_UNLINK:
        r = unlinkat(folder, name, S_ISDIR(f->mode) ? AT_REMOVEDIR : 0);
        break;
    case _IO_CONNECT_MKNOD:
        if (S_ISDIR(f->mode)) r = mkdirat(folder, name, f->mode & ~(mode_t)S_IFMT);
        else if (S_ISFIFO(f->mode)) r = mkfifoat(folder, name, f->mode & ~(mode_t)S_IFMT);
        else r = mknodat(folder, name, (mode_t)f->mode, 0);
        break;
    case _IO_CONNECT_RENAME:
    case _IO_CONNECT_LINK:
        if (f->subtype == _IO_CONNECT_LINK && f->extra_type == _IO_CONNECT_EXTRA_SYMLINK) { r = symlinkat(with, folder, name); break; }
        if (f->subtype == _IO_CONNECT_LINK && f->extra_type != _IO_CONNECT_EXTRA_LINK) { r = -1; errno = ENOTSUP; break; }
        /*
         * The other name must be the key's to write as well: a second name in a folder the key may write would let it
         * write the file. And a folder with listed paths below it stays where the list expects it: moved, it would take
         * what is below it out of its rule, and another folder moved onto its name would stand in for it.
         */
        if (real_path(with, other, 0)) { r = -1; break; }
        if (!other[1]) { r = -1; errno = EBUSY; break; }
        if (!(other_rule = key_rule(key, other)) || !other_rule->write || key_leads(key, other, 0, inside) || key_leads(key, path, 0, inside)) {
            r = -1;
            errno = EACCES;
            break;
        }
        if ((other_folder = folder_of(other, &other_name)) == -1) { r = -1; break; }
        if (f->subtype == _IO_CONNECT_RENAME) r = renameat(other_folder, other_name, folder, name);
        /* linkat() gives the name itself a second name. link() would follow a link to a file that was never checked. */
        else r = linkat(other_folder, other_name, folder, name, 0);
        err = errno;
        close(other_folder);
        errno = err;
        break;
    default:
        r = -1;
        errno = ENOSYS;
    }
    err = r ? errno : EOK;
    close(folder);
    return err;
}

/* The next entry of a folder, or NULL at its end (errno 0) or on an error. */
static struct dirent *next_entry(struct handle *h)
{
    static __thread union { struct dirent d; char room[sizeof(struct dirent) + NAME_MAX + 8]; } entry;

    if (h->above) {
        /* Only the names that lead to listed paths, made up from the key's list. */
        if (!key_leads(key, h->folder, (int)h->made, entry.d.d_name)) { errno = 0; return NULL; }
        entry.d.d_ino = (ino_t)++h->made;
        entry.d.d_namelen = (int16_t)strlen(entry.d.d_name);
        entry.d.d_reclen = (int16_t)((offsetof(struct dirent, d_name) + (size_t)entry.d.d_namelen + 1 + 7) & ~(size_t)7);
        return &entry.d;
    }
    if (!h->dir) {
        /* opendir() and readdir() put together what every manager that has a part of the folder lists, as ls does here. */
        struct stat opened, listed;

        if (!(h->dir = opendir(h->folder))) return NULL;
        /* The folder is found by its name again here. If another folder has taken that name since the open, it isn't listed. */
        if (fstat(h->fd, &opened) || fstat(dirfd(h->dir), &listed) || opened.st_ino != listed.st_ino || opened.st_dev != listed.st_dev) {
            closedir(h->dir);
            h->dir = NULL;
            errno = EACCES;
            return NULL;
        }
        dircntl(h->dir, D_SETFLAG, D_FLAG_FILTER);
    }
    errno = 0;
    return readdir(h->dir);
}

/*
 * A folder is listed here rather than by its driver: one folder can have several drivers (the top folder has many),
 * and one file descriptor reaches only one of them. Returns -1 when the message isn't a folder's to answer here.
 */
static int folder_call(struct handle *h, const char *msg, uint32_t len, char *reply, uint32_t cap, long *status, uint32_t *reply_len)
{
    uint16_t type = *(const uint16_t *)msg;
    const struct _io_read *rd = (const struct _io_read *)msg;
    const struct _io_lseek *seek = (const struct _io_lseek *)msg;
    int listing = (type == _IO_READ || type == _IO_READ64) && len >= sizeof *rd && (rd->xtype & _IO_XTYPE_MASK) == _IO_XTYPE_READDIR;
    struct dirent *d;
    int err = EOK;

    if (!h->folder || !(listing || (type == _IO_LSEEK && len >= sizeof *seek))) return -1;
    pthread_mutex_lock(&h->listing);
    if (listing) {
        uint32_t room = rd->nbytes < cap ? rd->nbytes : cap, used = 0;

        for (;;) {
            if (!(d = h->held) && !(d = next_entry(h))) { err = errno; break; }
            if (used + (uint32_t)d->d_reclen > room) {
                if (!h->held && (h->held = malloc((size_t)d->d_reclen))) memcpy(h->held, d, (size_t)d->d_reclen);
                if (!used) err = EINVAL;    /* the caller's buffer can't take even one entry */
                break;
            }
            memcpy(reply + used, d, (size_t)d->d_reclen);
            ((struct dirent *)(reply + used))->d_offset = h->handed++;
            used += (uint32_t)d->d_reclen;
            if (d == h->held) { free(h->held); h->held = NULL; }
        }
        if (used) err = EOK;
        *status = used;
        *reply_len = used;
    } else if (seek->whence == SEEK_SET) {
        /* rewinddir() and seekdir(): back to the start, then past as many entries as the place asked for. */
        if (h->dir) rewinddir(h->dir);
        free(h->held);
        h->held = NULL;
        h->made = 0;
        for (h->handed = 0; (uint64_t)h->handed < seek->offset && next_entry(h); h->handed++);
        *(uint64_t *)reply = (uint64_t)h->handed;
        *status = 0;
        *reply_len = cap < sizeof(uint64_t) ? cap : sizeof(uint64_t);
    } else err = EINVAL;
    pthread_mutex_unlock(&h->listing);
    return err;
}

/* Types outside the io range are a program's own messages; they go to the service untouched. */
static int is_io(const void *msg)
{
    uint16_t type = *(const uint16_t *)msg;
    return type >= _IO_BASE && type <= _IO_MAX;
}

/*
 * The io messages a forwarder relays for an open file. The rest of the io range is not for a file that is already
 * open, or not for another machine to send: a connect message, which names a path of its own, a close, a dup,
 * a request to be sent an event.
 */
static int relayed(uint16_t type)
{
    switch (type) {
    case _IO_READ: case _IO_WRITE: case _IO_STAT: case _IO_DEVCTL: case _IO_PATHCONF: case _IO_LSEEK: case _IO_CHMOD:
    case _IO_CHOWN: case _IO_UTIME: case _IO_LOCK: case _IO_SPACE: case _IO_MSG: case _IO_SYNC: case _IO_ACL:
    case _IO_READ64: case _IO_WRITE64: case _IO_UTIME64:
        return 1;
    default:
        return 0;
    }
}

/* What a file opened under a read-only rule may be sent: messages that only bring data back. */
static int only_reads(const void *msg, uint32_t len)
{
    switch (*(const uint16_t *)msg) {
    case _IO_READ:
    case _IO_READ64:
    case _IO_STAT:
    case _IO_LSEEK:
    case _IO_PATHCONF:
        return 1;
    case _IO_DEVCTL:
        /* A device-control call that takes nothing in and only hands data out, like reading a port's settings. */
        return len >= sizeof(struct _io_devctl) && (((const struct _io_devctl *)msg)->dcmd & _POSIX_DEVDIR_TOFROM) == _POSIX_DEVDIR_FROM;
    case _IO_ACL:
        return len >= sizeof(struct _io_acl) && ((const struct _io_acl *)msg)->subtype != _IO_ACL_SET;
    default:
        return 0;
    }
}

static uint32_t reply_length(uint16_t type, long status, const void *reply, uint32_t cap)
{
    switch (type) {
    case _IO_READ:
    case _IO_READ64:
        return status > 0 ? ((uint64_t)status < cap ? (uint32_t)status : cap) : 0;
    case _IO_WRITE:
    case _IO_WRITE64:
        return 0;
    case _IO_DEVCTL: {
        const struct _io_devctl_reply *o = reply;
        uint64_t n;
        if (cap < sizeof *o) return cap;
        n = sizeof *o + (uint64_t)o->nbytes;
        return n < cap ? (uint32_t)n : cap;
    }
    default:
        return cap;
    }
}

/*
 * The end of an answer leaves at the priority this thread waits at. Once the forwarder holds a whole answer it may
 * send its next request on this connection, and that request must not find the thread still at the last caller's
 * priority, where the machine's own work could keep it from being read.
 */
static int reply_frame(struct link *s, const struct frame *in, int64_t status, uint32_t error, const void *data, uint32_t len)
{
    struct frame out = { .kind = in->kind, .request = in->request, .status = status, .error = error,
                         .len = len, .token = in->token };
    uint32_t early = len > ANSWER_END ? len - ANSWER_END : 0;

    if (!early && wait_prio) pthread_setschedprio(pthread_self(), wait_prio);
    if (link_write(s, &out, sizeof out)) return -1;
    if (early) {
        if (link_write(s, data, early)) return -1;
        if (wait_prio) pthread_setschedprio(pthread_self(), wait_prio);
    }
    return len ? link_write(s, (const char *)data + early, len - early) : 0;
}

/* One raw message for an open file, answered by its driver, or here when it lists a folder. Returns -1 when the connection is gone. */
static int do_msg(struct link *s, struct session *n, struct handle *h, struct frame *f, char *payload)
{
    struct _io_combine *hdr = (struct _io_combine *)payload;
    uint16_t type = hdr->type;
    uint32_t cap = f->cap < MAX_REPLY ? f->cap : MAX_REPLY, reply_len = 0;
    struct flight fl;
    long status = 0;
    char *reply;
    int err;

    if (!(reply = calloc(1, (size_t)cap + sizeof(uint64_t)))) return reply_frame(s, f, 0, ENOMEM, NULL, 0);
    if ((err = folder_call(h, payload, f->len, reply, cap, &status, &reply_len)) == -1) {
        if (is_io(payload) && !relayed(type)) err = ENOSYS;
        else if (h->stat_only ? type != _IO_STAT : !h->write && !only_reads(payload, f->len)) {
            say(SLOG2_DEBUG1, "%s: msg type %#x refused: this path is read-only for the key", key->name, type);
            err = EACCES;
        } else if (flight_add(&fl, n, h->token, f->request)) err = EINTR;
        else {
            if (is_io(payload)) hdr->combine_len &= (uint16_t)~_IO_COMBINE_FLAG;
            /* A read may not ask the driver for more than the reply buffer we hold. */
            if (type == _IO_READ && f->len >= sizeof(struct _io_read) && ((struct _io_read *)payload)->nbytes > cap)
                ((struct _io_read *)payload)->nbytes = cap;
            status = MsgSend(h->fd, payload, f->len, reply, cap);
            err = status == -1 ? errno : EOK;
            flight_remove(&fl);
            if (!err) reply_len = reply_length(type, status, reply, cap);
        }
    }
    tally->calls++;
    if (err == EACCES) tally->refused++;
    if (err) say(SLOG2_DEBUG1, "%s: msg type %#x len %u cap %u, caller's priority %u: %s", key->name, type, f->len, cap, f->prio, strerror(err));
    else say(SLOG2_DEBUG1, "%s: msg type %#x len %u cap %u, caller's priority %u: returned %ld", key->name, type, f->len, cap, f->prio, status);
    err = err ? reply_frame(s, f, 0, (uint32_t)err, NULL, 0) : reply_frame(s, f, status, 0, reply, reply_len);
    free(reply);
    return err;
}

/* A connection that carries a session's requests, one at a time, until it closes. */
static void work(struct link *s, struct frame *joining)
{
    struct member me = { .sock = link_sock(s) };
    struct session *n = session_join(joining->token, &me);
    char *payload = NULL;

    if (reply_frame(s, joining, 0, n ? 0 : ESTALE, NULL, 0) || !n) {
        if (n) session_leave(n, &me);
        return;
    }
    tally->connections++;
    for (;;) {
        struct handle *h = NULL;
        struct frame f;
        int gone;

        free(payload);
        payload = NULL;
        if (link_read(s, &f, sizeof f) || f.len > MAX_PAYLOAD) break;
        /* From here until the end of its answer this thread works at the caller's priority, never above the one it waits at, and the driver it calls inherits it. */
        if (wait_prio) pthread_setschedprio(pthread_self(), carried(f.prio));
        if (f.len) {
            payload = malloc((size_t)f.len + 1);
            if (!payload || link_read(s, payload, f.len)) break;
            payload[f.len] = 0;
        }

        if (f.kind == F_PATH && payload && f.path_len && f.path_len <= f.len && !payload[f.path_len - 1]) {
            char *out = NULL;
            uint32_t out_len = 0;
            uint64_t token = 0;
            struct flight fl;
            int err = EINTR;

            /* An open can wait, as a FIFO's does for its other end, so it can be interrupted like a call on an open file. */
            if (!flight_add(&fl, n, 0, f.request)) {
                err = do_path(n, &f, payload, payload + f.path_len, &token, &out, &out_len);
                flight_remove(&fl);
            }
            tally->calls++;
            if (err == EACCES) tally->refused++;

            say(SLOG2_DEBUG1, "%s: path request %u on %s, ioflag %#x mode %#o -> %s", key->name, f.subtype, payload, f.arg, f.mode, err ? strerror(err) : "ok");
            f.token = token;
            gone = reply_frame(s, &f, 0, (uint32_t)err, out, err ? 0 : out_len);
            free(out);
            if (gone) break;
            continue;
        }
        if (f.kind == F_CANCEL) {
            flight_cancel(n, f.token, f.request);
            if (reply_frame(s, &f, 0, 0, NULL, 0)) break;
            continue;
        }
        if (f.kind == F_CLOSE) {
            if ((h = handle_ref(n, f.token, 1))) handle_unref(h);
            if (reply_frame(s, &f, 0, h ? 0 : EBADF, NULL, 0)) break;
            continue;
        }
        if (!(h = handle_ref(n, f.token, 0))) {
            if (reply_frame(s, &f, 0, EBADF, NULL, 0)) break;
            continue;
        }
        if (f.kind == F_MSG && f.len >= sizeof(uint16_t) && (!is_io(payload) || f.len >= sizeof(struct _io_combine))) {
            gone = do_msg(s, n, h, &f, payload);
        } else if (f.kind == F_POLL && !h->stat_only) {
            struct pollfd p[2] = { { .fd = h->fd, .events = (short)f.arg }, { .fd = link_sock(s), .events = POLLIN } };
            struct flight fl;
            int r = -1, err = EINTR;

            if (!flight_add(&fl, n, h->token, f.request)) {
                r = poll(p, 2, f.cap == FOREVER ? -1 : (int)f.cap);
                err = errno;
                flight_remove(&fl);
            }
            /* The forwarder hung up while we waited. */
            gone = (r > 0 && p[1].revents && !p[0].revents) || reply_frame(s, &f, r > 0 ? p[0].revents : 0, r < 0 ? (uint32_t)err : 0, NULL, 0);
        } else {
            gone = reply_frame(s, &f, 0, EINVAL, NULL, 0);
        }
        handle_unref(h);
        if (gone) break;
    }
    free(payload);
    tally->connections--;
    session_leave(n, &me);
}

/* A session's first connection: after the greeting nothing is sent on it, and its end is the session's end. */
static void hold_session(struct link *s, struct frame *hello, const char *from)
{
    struct session *n = calloc(1, sizeof *n);
    char byte;
    int count, silent;

    if (!n || random_token(&n->id)) { free(n); return; }
    n->refs = 1;
    pthread_mutex_lock(&lock);
    n->next = sessions;
    sessions = n;
    pthread_mutex_unlock(&lock);
    link_watch(s, hello->cap >= 1 && hello->cap <= 3600 ? (int)hello->cap : 3);
    hello->token = n->id;
    errno = 0;
    if (!reply_frame(s, hello, 0, 0, NULL, 0)) {
        say(SLOG2_INFO, "%s: %s connected", key->name, from);
        tally->machines++;
        link_read(s, &byte, 1);
        tally->machines--;
    }
    silent = errno == ETIMEDOUT;
    count = session_end(n);
    say(SLOG2_WARNING, "%s: %s %s. Closed the files it had open here (%d)", key->name, from, silent ? "stopped answering" : "went away", count);
}

static void *serve(void *arg)
{
    struct conn *c = arg;
    char from[INET_ADDRSTRLEN];
    struct frame f;
    struct link *s;

    inet_ntop(AF_INET, &c->from.sin_addr, from, sizeof from);
    /* Until the key is proven this thread works at the server's own priority, so whoever connects without one gets no
       more than that, and doesn't hold a thread here for long. */
    s = link_open(setup, c->sock, 1, HANDSHAKE_SECONDS);
    if (!s) {
        say(SLOG2_WARNING, "%s: turned away %s: it doesn't hold this key", key->name, from);
        close(c->sock);
        free(c);
        return NULL;
    }
    free(c);
    if (wait_prio) pthread_setschedprio(pthread_self(), wait_prio);
    if (!link_read(s, &f, sizeof f) && !f.len) {
        if (f.kind == F_HELLO) hold_session(s, &f, from);
        else if (f.kind == F_JOIN) work(s, &f);
    }
    link_close(s);
    return NULL;
}

static const unsigned CHANGE_USER[] = { PROCMGR_AID_SETUID, PROCMGR_AID_SETGID };
static const unsigned GIVE_UP[] = { PROCMGR_AID_SETUID, PROCMGR_AID_SETGID, PROCMGR_AID_PATHSPACE };

/* Becomes the key's user for good: after this the process can't become anyone else. */
static int become(const struct key *k)
{
    if ((k->uid != getuid() || k->gid != getgid()) && (initgroups(k->user, k->gid) || setgid(k->gid) || setuid(k->uid))) return -1;
    return rights_give_up(CHANGE_USER, 2);
}

/* The whole life of one key's process. */
static int serve_key(const struct key *k, int detail)
{
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons((uint16_t)k->port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    struct sigaction sa = { .sa_handler = on_cancel };
    struct sched_param own;
    int one = 1, failing = 0, ls, policy, err;

    key = k;
    log_start("srv", detail);
    if (become(k)) { say(SLOG2_ERROR, "%s: can't become user %s: %s", k->name, k->user, strerror(errno)); return 1; }
    if (!(setup = link_setup(k, 1))) { say(SLOG2_ERROR, "%s: can't set up TLS", k->name); return 1; }
    umask(0);   /* a new file's permissions are the ones the remote program asked for, its own mask already taken off */
    /* A proven connection's thread waits for work at the carry priority, so a low-priority caller's last message never
       delays noticing a high-priority one. Tried now, so a server that may not go that high says so when it starts. This
       thread, which takes new connections, stays at the server's own priority. */
    pthread_getschedparam(pthread_self(), &policy, &own);
    if (wait_prio && ((err = pthread_setschedprio(pthread_self(), wait_prio)) || (err = pthread_setschedprio(pthread_self(), own.sched_priority)))) {
        say(SLOG2_ERROR, "%s: can't wait at priority %d: %s", k->name, wait_prio, strerror(err));
        return 1;
    }

    sigaction(SIGUSR1, &sa, NULL);   /* no SA_RESTART: a cancelled MsgSend must come back with EINTR */
    signal(SIGPIPE, SIG_IGN);

    ls = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (ls == -1 || bind(ls, (struct sockaddr *)&addr, sizeof addr) || listen(ls, 64)) {
        say(SLOG2_ERROR, "%s: can't listen on port %d: %s", k->name, k->port, strerror(errno));
        return 1;
    }
    say(SLOG2_INFO, "%s: serving on port %d as user %s, %d paths listed", k->name, k->port, k->user, k->nrules);

    for (;;) {
        struct conn *c = calloc(1, sizeof *c);
        socklen_t len = sizeof c->from;
        pthread_attr_t attr;
        pthread_t t;

        if (c) c->sock = accept(ls, (struct sockaddr *)&c->from, &len);
        if (!c || c->sock == -1) {
            int err = errno;

            free(c);
            if (err == EINTR || err == ECONNABORTED) continue;
            /* Out of file descriptors or memory, most likely: said once, and tried again when some may be free. */
            if (err != failing) say(SLOG2_ERROR, "%s: can't take a new connection: %s", k->name, strerror(err));
            failing = err;
            usleep(100000);
            continue;
        }
        failing = 0;
        setsockopt(c->sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &attr, serve, c)) { close(c->sock); free(c); }
        pthread_attr_destroy(&attr);
    }
}

/* What the first process keeps of each key once the secrets are wiped: enough to name it in the status file and the log. */
static struct { char name[64], user[64]; int port; _Atomic int ended; } served[MAX_KEYS];
static int nserved;

/* The text of /dev/slashnet/serving. */
static size_t status_text(char *text, size_t size)
{
    size_t at = 0;
    int i, len;

    for (i = 0; i < nserved && at < size - 1; i++) {
        const struct tally *t = &tally[i];
        if (served[i].ended) len = snprintf(text + at, size - at, "key %s: its process ended, so it is not served\n", served[i].name);
        else len = snprintf(text + at, size - at, "key %s, port %d, as user %s: machines connected %u, connections %u, open files %u, calls %lu, refused %lu\n",
                            served[i].name, served[i].port, served[i].user, t->machines, t->connections, t->files, t->calls, t->refused);
        at += len < 0 ? 0 : (size_t)len < size - at ? (size_t)len : size - at - 1;
    }
    return at;
}

static void *show_status(void *arg)
{
    dispatch_context_t *ctp = dispatch_context_alloc(arg);

    while (ctp && (ctp = dispatch_block(ctp))) dispatch_handler(ctp);
    return NULL;
}

int main(int argc, char **argv)
{
    static struct key keys[MAX_KEYS];
    const char *file = KEYS_FILE;
    pid_t pids[MAX_KEYS], pid;
    dispatch_t *dpp;
    pthread_t t;
    int opt, n, i, status, detail = 0;

    while ((opt = getopt(argc, argv, "f:c:vK:")) != -1) {
        if (opt == 'f') file = optarg;
        else if (opt == 'c') wait_prio = atoi(optarg);
        else if (opt == 'v') detail = 1;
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

    tally = mmap(NULL, sizeof *tally * MAX_KEYS, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (tally == MAP_FAILED) { perror("mmap"); return 1; }

    /* One process for each key, so no process ever holds another key's secret or another key's user. */
    for (i = 0; i < n; i++) {
        strcpy(served[i].name, keys[i].name);
        strcpy(served[i].user, keys[i].user);
        served[i].port = keys[i].port;
        if ((pids[i] = fork()) == -1) { perror("fork"); return 1; }
        if (pids[i] == 0) {
            const struct key mine = keys[i];
            memset(keys, 0, sizeof keys);
            tally += i;
            return serve_key(&mine, detail);
        }
    }
    memset(keys, 0, sizeof keys);
    nserved = n;

    /* The status file is the one thing the first process does from here on. A server started without the right to take
       a place in the path space serves its keys all the same, and says the file is missing. */
    if (!(dpp = dispatch_create()) || status_attach(dpp, STATUS_FILE, status_text) || pthread_create(&t, NULL, show_status, dpp))
        fprintf(stderr, "%s: no status file at %s: %s\n", argv[0], STATUS_FILE, strerror(errno));
    if (rights_give_up(GIVE_UP, 3)) { perror("giving up the rights needed only to start"); return 1; }

    /* A key's process that ends takes only its own key down. The others go on serving theirs. */
    while ((pid = wait(&status)) != -1)
        for (i = 0; i < n; i++)
            if (pids[i] == pid) {
                served[i].ended = 1;
                fprintf(stderr, "%s: the process for key %s ended. The key is not served until %s is started again\n", argv[0], served[i].name, argv[0]);
            }
    return 1;
}
