/*
 * Shows what a program sees when the other machine goes away and comes back: every half second it reads
 * from a file it has had open since it started, and opens the same path afresh. It never reopens the first file.
 * hold <path> <seconds>
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    double start = now(), before, took;
    int held, fresh, read_err, open_err, i;
    char c;

    if (argc != 3) { fprintf(stderr, "usage: %s path seconds\n", argv[0]); return 2; }
    if ((held = open(argv[1], O_RDONLY)) == -1) { perror(argv[1]); return 1; }
    for (i = 0; i < atoi(argv[2]) * 2; i++) {
        read_err = pread(held, &c, 1, 0) == 1 ? 0 : errno;
        before = now();
        fresh = open(argv[1], O_RDONLY);
        open_err = errno;
        took = now() - before;
        if (fresh != -1) close(fresh);
        printf("%5.1f s   the file already open: %-36s a new open: %s (%.0f ms)\n", now() - start,
               read_err ? strerror(read_err) : "reads", fresh != -1 ? "works" : strerror(open_err), took * 1000);
        fflush(stdout);
        if (now() - before < 0.5) usleep((useconds_t)((0.5 - (now() - before)) * 1e6));
    }
    return 0;
}
