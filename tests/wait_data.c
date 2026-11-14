/* Waits with poll() until the file has data, then reads it, as many times as asked. Prints how long each wait was. */
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct pollfd p = { .events = POLLIN };
    struct timespec a, b;
    char buf[256];
    ssize_t n;
    int r, times = argc > 3 ? atoi(argv[3]) : 1;

    if (argc < 2) { fprintf(stderr, "usage: %s path [timeout ms] [times]\n", argv[0]); return 2; }
    if ((p.fd = open(argv[1], O_RDONLY | O_NOCTTY)) == -1) { perror("open"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    while (times--) {
        clock_gettime(CLOCK_MONOTONIC, &a);
        r = poll(&p, 1, argc > 2 ? atoi(argv[2]) : 30000);
        clock_gettime(CLOCK_MONOTONIC, &b);
        printf("poll returned %d, revents %#x, after %.3f s\n", r, (unsigned)p.revents,
               (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9);
        if (r <= 0) return 1;
        n = read(p.fd, buf, sizeof buf - 1);
        if (n <= 0) { printf("read %zd bytes\n", n); return 1; }
        buf[n] = 0;
        printf("read %zd bytes: %s\n", n, buf);
    }
    return 0;
}
