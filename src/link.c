#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/ssl.h>
#include <sys/socket.h>

#include "link.h"

struct link {
    SSL *ssl;
    int sock;
};

struct setup {
    SSL_CTX *ctx;
    struct key key;
};

static int key_index = -1;

static const struct key *key_of(SSL *ssl) { return &((struct setup *)SSL_CTX_get_ex_data(SSL_get_SSL_CTX(ssl), key_index))->key; }

/* The server's side: the other machine names a key; it gets in only if that is the key this process serves. */
static unsigned int server_key(SSL *ssl, const char *identity, unsigned char *psk, unsigned int max)
{
    const struct key *k = key_of(ssl);
    if (!identity || strcmp(identity, k->name) || max < KEY_BYTES) return 0;
    memcpy(psk, k->secret, KEY_BYTES);
    return KEY_BYTES;
}

static unsigned int client_key(SSL *ssl, const char *hint, char *identity, unsigned int max_identity, unsigned char *psk, unsigned int max)
{
    const struct key *k = key_of(ssl);
    (void)hint;
    if (max < KEY_BYTES || strlen(k->name) >= max_identity) return 0;
    strcpy(identity, k->name);
    memcpy(psk, k->secret, KEY_BYTES);
    return KEY_BYTES;
}

void *link_setup(const struct key *key, int server)
{
    struct setup *s = calloc(1, sizeof *s);

    if (!s || !(s->ctx = SSL_CTX_new(server ? TLS_server_method() : TLS_client_method()))) return NULL;
    s->key = *key;
    if (key_index == -1) key_index = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, NULL);
    SSL_CTX_set_ex_data(s->ctx, key_index, s);
    SSL_CTX_set_min_proto_version(s->ctx, TLS1_3_VERSION);
    /* A pre-shared key given this way goes with SHA-256, so this is the one cipher suite both sides offer. */
    SSL_CTX_set_ciphersuites(s->ctx, "TLS_AES_128_GCM_SHA256");
    if (server) SSL_CTX_set_psk_server_callback(s->ctx, server_key);
    else SSL_CTX_set_psk_client_callback(s->ctx, client_key);
    /* Each connection is short of state worth resuming, and tickets would add a round of messages after the handshake. */
    SSL_CTX_set_num_tickets(s->ctx, 0);
    SSL_CTX_set_session_cache_mode(s->ctx, SSL_SESS_CACHE_OFF);
    return s;
}

/* The call would have to wait: a signal interrupted it, or the socket's time limit ran out. */
static int again(SSL *ssl, int r)
{
    int e = SSL_get_error(ssl, r);
    return e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE;
}

int link_wait(struct link *l, int ms)
{
    struct pollfd p = { .fd = l->sock, .events = POLLIN };
    return SSL_pending(l->ssl) > 0 || poll(&p, 1, ms) == 1;
}

void link_watch(struct link *l, int seconds)
{
    int on = 1, each = 1, probes = seconds > 1 ? seconds - 1 : 1;

    setsockopt(l->sock, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
    setsockopt(l->sock, IPPROTO_TCP, TCP_KEEPIDLE, &each, sizeof each);
    setsockopt(l->sock, IPPROTO_TCP, TCP_KEEPINTVL, &each, sizeof each);
    setsockopt(l->sock, IPPROTO_TCP, TCP_KEEPCNT, &probes, sizeof probes);
}

struct link *link_open(void *setup, int sock, int server, int seconds)
{
    struct link *l = calloc(1, sizeof *l);
    struct timespec now, end;
    int err = ENOMEM;

    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_sec += seconds;
    if (l && (l->ssl = SSL_new(((struct setup *)setup)->ctx)) && SSL_set_fd(l->ssl, sock) == 1) {
        /* The whole handshake has the time limit, not each step of it: the socket doesn't block, and the waits are counted. */
        fcntl(sock, F_SETFL, O_NONBLOCK);
        for (;;) {
            struct pollfd p = { .fd = sock, .events = POLLIN };
            int r = server ? SSL_accept(l->ssl) : SSL_connect(l->ssl);
            long ms;

            if (r == 1) {
                fcntl(sock, F_SETFL, 0);
                l->sock = sock;
                return l;
            }
            r = SSL_get_error(l->ssl, r);
            if (r != SSL_ERROR_WANT_READ && r != SSL_ERROR_WANT_WRITE) { err = EACCES; break; }
            clock_gettime(CLOCK_MONOTONIC, &now);
            ms = (long)(end.tv_sec - now.tv_sec) * 1000 + (end.tv_nsec - now.tv_nsec) / 1000000;
            if (seconds && ms <= 0) { err = ETIMEDOUT; break; }
            if (r == SSL_ERROR_WANT_WRITE) p.events = POLLOUT;
            poll(&p, 1, seconds ? (int)ms : -1);
        }
    }
    if (l && l->ssl) SSL_free(l->ssl);
    free(l);
    errno = err;
    return NULL;
}

void link_close(struct link *l)
{
    if (!l) return;
    SSL_shutdown(l->ssl);
    SSL_free(l->ssl);
    close(l->sock);
    free(l);
}

int link_sock(const struct link *l) { return l->sock; }

int link_read(struct link *l, void *buf, size_t n)
{
    char *p = buf;
    while (n) {
        int r = SSL_read(l->ssl, p, n > (1 << 30) ? (1 << 30) : (int)n);
        /* A signal that interrupts a thread here must not lose the connection: the call is made again. */
        if (r <= 0) { if (again(l->ssl, r)) continue; return -1; }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

int link_write(struct link *l, const void *buf, size_t n)
{
    const char *p = buf;
    while (n) {
        int r = SSL_write(l->ssl, p, n > (1 << 30) ? (1 << 30) : (int)n);
        if (r <= 0) { if (again(l->ssl, r)) continue; return -1; }
        p += r;
        n -= (size_t)r;
    }
    return 0;
}
