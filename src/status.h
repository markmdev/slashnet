#ifndef STATUS_H
#define STATUS_H

#include <stddef.h>
#include <sys/dispatch.h>

/*
 * A small read-only text file in the path space, such as /dev/slashnet/b: `cat` it, or run `slashnet status`.
 * `write` fills the text each time the file is read from its start. Returns -1 with errno if the place can't be taken.
 */
int status_attach(dispatch_t *dpp, const char *path, size_t (*write)(char *text, size_t size));

#endif
