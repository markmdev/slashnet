/*
 * Reads with the caller's own time limit, the way a real-time program bounds a call: TimerTimeout() before read().
 *   timeout <path> <limit in ms> [times] [seconds to wait between the open and the first read] [data]
 * Prints how long each read took to come back and what it came back with, then how long close() took. With "data"
 * it prints what the reads brought back and nothing else, to check that no byte is lost when a read's limit runs
 * out just as the device answers.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>

static double ms_since(const struct timespec *a)
{
    struct timespec b;
    clock_gettime(CLOCK_MONOTONIC, &b);
    return (double)(b.tv_sec - a->tv_sec) * 1e3 + (double)(b.tv_nsec - a->tv_nsec) / 1e6;
}

int main(int argc, char **argv)
{
    int times = argc > 3 ? atoi(argv[3]) : 1, data = argc > 5, fd, gave_up = 0;
    double slowest = 0;
    struct timespec a;
    char buf[256];

    if (argc < 3) { fprintf(stderr, "usage: %s path limit-ms [times] [seconds before the first read] [data]\n", argv[0]); return 2; }
    if ((fd = open(argv[1], O_RDONLY | O_NOCTTY)) == -1) { perror("open"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 4) sleep((unsigned)atoi(argv[4]));
    while (times--) {
        uint64_t limit = (uint64_t)atoi(argv[2]) * 1000000u;
        double took;
        ssize_t n;

        clock_gettime(CLOCK_MONOTONIC, &a);
        TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &limit, NULL);
        n = read(fd, buf, sizeof buf);
        took = ms_since(&a);
        if (n < 0) {
            gave_up++;
            if (took > slowest) slowest = took;
        }
        if (data) { if (n > 0) fwrite(buf, 1, (size_t)n, stdout); }
        else if (n < 0) printf("read came back after %.1f ms: %s\n", took, strerror(errno));
        else printf("read came back after %.1f ms with %zd bytes\n", took, n);
    }
    if (data) fprintf(stderr, "%d reads ran into the limit, the slowest back after %.1f ms\n", gave_up, slowest);
    clock_gettime(CLOCK_MONOTONIC, &a);
    close(fd);
    if (!data) printf("close took %.1f ms\n", ms_since(&a));
    return 0;
}
