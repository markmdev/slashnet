/*
 * Keeps the pole of demo/pole-machine standing. It reads where the cart and the pole are from a serial port, a line
 * 100 times a second, and answers each with how hard to push the cart. An ordinary program, with nothing in it about
 * a network:
 *
 *   balance /dev/sersensor1            on the machine the port is on
 *   balance /net/arm/dev/sersensor1    from another machine
 *
 * Once a second it prints how the pole leans, and the longest it waited between two reports in that second.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* Newtons of push for each metre the cart is off the middle, each m/s it moves, each radian the pole leans and each
   rad/s it leans further: the best ones for this cart and pole when a push costs something (a linear-quadratic
   regulator, worked out for a report every 10 ms). */
static const double GAIN[4] = { 12.79, 15.54, 95.59, 23.27 };

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    struct termios tio;
    char in[512], out[32];
    size_t have = 0;
    double last = 0, second = 0, longest = 0;
    int fd, commands = 0;

    if (argc < 2) { fprintf(stderr, "usage: %s <serial port>\n", argv[0]); return 2; }
    if ((fd = open(argv[1], O_RDWR | O_NOCTTY)) == -1) { perror(argv[1]); return 1; }
    /* Bytes as they come: no echo, no line editing, and a read returns as soon as there is anything. */
    if (tcgetattr(fd, &tio) == -1) { perror("serial settings"); return 1; }
    cfmakeraw(&tio);
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &tio) == -1 || tcflush(fd, TCIFLUSH) == -1) { perror("serial settings"); return 1; }
    setvbuf(stdout, NULL, _IOLBF, 0);

    for (;;) {
        int x, v, a, w, len;
        char *end, *line;
        ssize_t n = read(fd, in + have, sizeof in - 1 - have);
        double t;

        if (n <= 0) { perror("read"); return 1; }
        have += (size_t)n;
        in[have] = 0;
        if (!(end = strrchr(in, '\n'))) {
            if (have == sizeof in - 1) have = 0;
            continue;
        }
        /* Only the newest whole report counts: after a wait, the older ones say where the pole was. */
        *end = 0;
        line = strrchr(in, '\n');
        line = line ? line + 1 : in;
        n = sscanf(line, "%d %d %d %d", &x, &v, &a, &w);
        have = strlen(end + 1);
        memmove(in, end + 1, have + 1);
        if (n != 4) continue;

        len = snprintf(out, sizeof out, "%d\n", (int)(1000 * (GAIN[0] * x / 1e3 + GAIN[1] * v / 1e3 + GAIN[2] * a / 1e4 + GAIN[3] * w / 1e3)));
        if (write(fd, out, (size_t)len) != len) { perror("write"); return 1; }

        t = now();
        if (last && t - last > longest) longest = t - last;
        last = t;
        commands++;
        if (!second) second = t;
        if (t - second >= 1) {
            printf("lean %+5.1f degrees, %3d commands, longest wait %.1f ms\n", a / 1e4 * 57.29578, commands, longest * 1e3);
            second = t;
            commands = 0;
            longest = 0;
        }
    }
}
