#ifndef KEYS_H
#define KEYS_H

#include <stddef.h>
#include <sys/types.h>

#define KEY_BYTES 32
#define MAX_RULES 32

struct rule {
    char path[256];
    int  write;             /* 0: read-only. 1: read and write */
};

/* One key as the owning machine's keys file describes it. A key file on a machine that uses it holds only the name
 * and the secret. */
struct key {
    char name[64];
    unsigned char secret[KEY_BYTES];
    int  has_secret;
    int  port;
    char user[64];
    uid_t uid;
    gid_t gid;
    struct rule rules[MAX_RULES];
    int  nrules;
};

/* Reads every key in a file. Returns how many, or -1 with a message on stderr. */
int keys_read(const char *file, struct key *keys, int max);

/* Prints a new key with a fresh secret, in the form both machines' files take. */
int key_make(const char *name);

/* The rule that covers a path already made absolute and free of links: the longest listed path at or above it. */
const struct rule *key_rule(const struct key *k, const char *path);

/* The n-th name inside a folder that leads to a listed path, for a folder above them. 0 when there is none. */
int key_leads(const struct key *k, const char *folder, int n, char *name);

#endif
