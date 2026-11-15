/*
 * The keys file. On the machine that owns the devices it says, for each key, the port it is served on, the one user
 * its calls run as, and the paths it may open:
 *
 *     key brain
 *       secret 5f0c...            64 hex digits
 *       port 7333
 *       user robot
 *       allow rw /dev/ser1
 *       allow ro /dev/qpp
 *
 * On a machine that uses the key, a key file is the first two lines of that.
 */
#include <ctype.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "keys.h"

static int hex(const char *s, unsigned char *out, size_t n)
{
    size_t i;
    if (strlen(s) != n * 2) return -1;
    for (i = 0; i < n; i++) {
        unsigned v;
        if (!isxdigit((unsigned char)s[2 * i]) || !isxdigit((unsigned char)s[2 * i + 1])) return -1;
        sscanf(s + 2 * i, "%2x", &v);
        out[i] = (unsigned char)v;
    }
    return 0;
}

int keys_read(const char *file, struct key *keys, int max)
{
    FILE *f = fopen(file, "r");
    char line[512], word[32], a[300], b[300];
    struct key *k = NULL;
    int n = 0, at = 0;

    if (!f) { perror(file); return -1; }
    while (fgets(line, sizeof line, f)) {
        int got;

        at++;
        a[0] = b[0] = 0;
        got = sscanf(line, "%31s %299s %299s", word, a, b);
        if (got < 1 || word[0] == '#') continue;
        if (!strcmp(word, "key") && got == 2) {
            if (n == max) { fprintf(stderr, "%s: more than %d keys\n", file, max); goto bad; }
            k = &keys[n++];
            memset(k, 0, sizeof *k);
            snprintf(k->name, sizeof k->name, "%s", a);
            continue;
        }
        if (!k) goto unreadable;
        if (!strcmp(word, "secret") && got == 2 && !hex(a, k->secret, KEY_BYTES)) k->has_secret = 1;
        else if (!strcmp(word, "port") && got == 2 && atoi(a) > 0 && atoi(a) < 65536) k->port = atoi(a);
        else if (!strcmp(word, "user") && got == 2) {
            struct passwd *pw = getpwnam(a);
            if (!pw) { fprintf(stderr, "%s line %d: no user named %s on this machine\n", file, at, a); goto bad; }
            snprintf(k->user, sizeof k->user, "%s", a);
            k->uid = pw->pw_uid;
            k->gid = pw->pw_gid;
        } else if (!strcmp(word, "allow") && got == 3 && (!strcmp(a, "ro") || !strcmp(a, "rw")) && b[0] == '/' && k->nrules < MAX_RULES) {
            struct rule *r = &k->rules[k->nrules++];
            size_t len = strlen(b);
            while (len > 1 && b[len - 1] == '/') b[--len] = 0;
            snprintf(r->path, sizeof r->path, "%s", b);
            r->write = a[1] == 'w';
        } else goto unreadable;
    }
    fclose(f);
    return n;

unreadable:
    fprintf(stderr, "%s line %d: can't read this line\n", file, at);
bad:
    fclose(f);
    return -1;
}

int key_make(const char *name)
{
    unsigned char secret[KEY_BYTES];
    int r = open("/dev/random", O_RDONLY), i;

    if (r == -1 || read(r, secret, sizeof secret) != sizeof secret) { perror("/dev/random"); return -1; }
    close(r);
    printf("key %s\n  secret ", name);
    for (i = 0; i < KEY_BYTES; i++) printf("%02x", secret[i]);
    printf("\n");
    return 0;
}

const struct rule *key_rule(const struct key *k, const char *path)
{
    const struct rule *best = NULL;
    size_t best_len = 0;
    int i;

    for (i = 0; i < k->nrules; i++) {
        const struct rule *r = &k->rules[i];
        size_t len = strlen(r->path);
        int covers = len == 1 || (!strncmp(path, r->path, len) && (path[len] == 0 || path[len] == '/'));
        if (covers && len >= best_len) { best = r; best_len = len; }
    }
    return best;
}

int key_leads(const struct key *k, const char *folder, int n, char *name)
{
    size_t at = strcmp(folder, "/") ? strlen(folder) : 0;   /* where, in a path below the folder, the slash before the next name is */
    int i, j;

    for (i = 0; i < k->nrules; i++) {
        const char *p = k->rules[i].path;
        size_t len;

        if (strncmp(p, folder, at) || p[at] != '/' || !p[at + 1]) continue;
        len = at + 1 + strcspn(p + at + 1, "/");
        for (j = 0; j < i; j++) {
            const char *q = k->rules[j].path;
            if (!strncmp(q, p, len) && (!q[len] || q[len] == '/')) break;
        }
        if (j < i) continue;    /* an earlier listed path already gave this name */
        if (n-- == 0) {
            memcpy(name, p + at + 1, len - at - 1);
            name[len - at - 1] = 0;
            return 1;
        }
    }
    return 0;
}
