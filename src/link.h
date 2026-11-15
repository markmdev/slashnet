#ifndef LINK_H
#define LINK_H

#include <stddef.h>

#include "keys.h"

/*
 * One connection between the two machines: TCP, under TLS 1.3 from the OpenSSL that ships with QNX 8.0,
 * with a pre-shared key and no certificates. A side that doesn't hold the key never gets past the handshake.
 */
struct link;

/* Once in a program, with the one key it uses: the forwarder's key for a machine, or the key a server process serves. */
void *link_setup(const struct key *key, int server);

/*
 * Does the handshake on a connected socket, within so many seconds, or with no limit when seconds is 0. NULL when it
 * fails, and the socket is still the caller's to close: errno is EACCES when the other side doesn't hold the key,
 * ETIMEDOUT when it didn't finish in time.
 */
struct link *link_open(void *setup, int sock, int server, int seconds);
void link_close(struct link *l);
int  link_sock(const struct link *l);

/* True when something arrives within ms milliseconds. */
int  link_wait(struct link *l, int ms);

/* From now on the connection ends by itself, with ETIMEDOUT, after about this many seconds without an answer from the other machine. */
void link_watch(struct link *l, int seconds);

/* Whole buffers, or -1 when the connection is gone. */
int link_read(struct link *l, void *buf, size_t n);
int link_write(struct link *l, const void *buf, size_t n);

#endif
