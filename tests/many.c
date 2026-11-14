/*
 * Several callers at once: each process creates a file of its own, writes it with one write(), reads it back,
 * checks every byte, renames it and removes it, round after round, while the others do the same.
 * many <folder> <processes> <rounds> <bytes in each file>
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fail(const char *what, const char *path)
{
    fprintf(stderr, "process %d: %s %s: %s\n", (int)getpid(), what, path, strerror(errno));
    return 1;
}

static int rounds_of(const char *folder, int rounds, size_t bytes)
{
    char first[1024], second[1024];
    unsigned char *out = malloc(bytes), *in = malloc(bytes);
    struct stat st;
    int r, fd;

    if (!out || !in) return 1;
    snprintf(first, sizeof first, "%s/many.%d", folder, (int)getpid());
    snprintf(second, sizeof second, "%s/many.%d.moved", folder, (int)getpid());
    for (r = 0; r < rounds; r++) {
        size_t i, got = 0;
        ssize_t n;

        for (i = 0; i < bytes; i++) out[i] = (unsigned char)(i * 31 + (size_t)getpid() + (size_t)r);
        if ((fd = open(first, O_WRONLY | O_CREAT | O_TRUNC, 0644)) == -1) return fail("create", first);
        if (write(fd, out, bytes) != (ssize_t)bytes) return fail("write", first);
        if (close(fd)) return fail("close", first);
        if (rename(first, second)) return fail("rename", first);
        if (stat(second, &st) || (size_t)st.st_size != bytes) return fail("stat", second);
        if ((fd = open(second, O_RDONLY)) == -1) return fail("open", second);
        while (got < bytes && (n = read(fd, in + got, bytes - got)) > 0) got += (size_t)n;
        close(fd);
        if (got != bytes || memcmp(in, out, bytes)) { errno = EIO; return fail("read back other bytes than written from", second); }
        if (unlink(second)) return fail("remove", second);
    }
    return 0;
}

int main(int argc, char **argv)
{
    struct timespec a, b;
    int procs, rounds, i, status, bad = 0;

    if (argc != 5) { fprintf(stderr, "usage: %s folder processes rounds bytes\n", argv[0]); return 2; }
    procs = atoi(argv[2]);
    rounds = atoi(argv[3]);
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (i = 0; i < procs; i++)
        if (fork() == 0) return rounds_of(argv[1], rounds, (size_t)atol(argv[4]));
    while (wait(&status) != -1) bad += !WIFEXITED(status) || WEXITSTATUS(status) != 0;
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("%d processes, %d rounds each, %s bytes a file: %d processes failed, %.1f s\n", procs, rounds, argv[4], bad,
           (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9);
    return bad != 0;
}
