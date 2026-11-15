/*
 * Times one small call on a file, many times, at a chosen priority: a read of 8 bytes, with -t the serial
 * driver's "get settings" device-control call, with -s <address> an I2C driver's "send, then receive" call that
 * reads two bytes from the device at that address, or with -o opening the file and closing it again.
 * Prints the spread of the times, with the slowest call on a line of its own. With -d it also prints how many calls
 * fell in each band of time, for a long run.
 */
#include <devctl.h>
#include <errno.h>
#include <fcntl.h>
#include <hw/i2c.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static int by_value(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static uint64_t now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/* A time in the unit a person would say it in. The text is overwritten by the next call. */
static const char *shown(uint64_t ns)
{
    static char text[32];
    if (ns < 100000u) snprintf(text, sizeof text, "%.0f us", ns / 1e3);
    else if (ns < 1000000000u) snprintf(text, sizeof text, "%.2f ms", ns / 1e6);
    else snprintf(text, sizeof text, "%.2f s", ns / 1e9);
    return text;
}

/* Register 0 of an I2C device: two bytes. Returns 0, or -1 with errno. */
static int i2c_read(int fd, unsigned address)
{
    struct { i2c_sendrecv_t ask; uint8_t bytes[2]; } m = { .ask = { .slave = { address, I2C_ADDRFMT_7BIT }, .send_len = 1, .recv_len = 2, .stop = 1 } };

    return (errno = devctl(fd, DCMD_I2C_SENDRECV, &m, sizeof m, NULL)) ? -1 : 0;
}

int main(int argc, char **argv)
{
    int prio = 0, count = 2000, gap_us = 2000, serial = 0, opens = 0, bands = 0, i2c = -1, opt, fd, i, slow1 = 0, slow10 = 0;
    uint64_t *t;

    while ((opt = getopt(argc, argv, "P:n:i:ts:od")) != -1) {
        if (opt == 'P') prio = atoi(optarg);
        else if (opt == 'n') count = atoi(optarg);
        else if (opt == 'i') gap_us = atoi(optarg);
        else if (opt == 't') serial = 1;
        else if (opt == 's') i2c = (int)strtol(optarg, NULL, 0);
        else if (opt == 'o') opens = 1;
        else if (opt == 'd') bands = 1;
    }
    if (optind >= argc) { fprintf(stderr, "usage: %s [-P priority] [-n count] [-i gap in us] [-t | -s address | -o] [-d] path\n", argv[0]); return 2; }
    if (prio && pthread_setschedprio(pthread_self(), prio)) { perror("priority"); return 1; }
    if ((fd = open(argv[optind], (i2c >= 0 ? O_RDWR : O_RDONLY) | O_NOCTTY)) == -1) { perror("open"); return 1; }
    if (!(t = malloc((size_t)count * sizeof *t))) return 1;

    for (i = 0; i < count; i++) {
        struct timespec gap = { .tv_nsec = (long)gap_us * 1000 };
        struct termios tio;
        char buf[8];
        uint64_t a = now();

        if (opens) {
            int again = open(argv[optind], O_RDONLY | O_NOCTTY);
            if (again == -1) { perror("open"); return 1; }
            close(again);
        } else if (i2c >= 0 ? i2c_read(fd, (unsigned)i2c) : serial ? tcgetattr(fd, &tio) : (read(fd, buf, sizeof buf) < 0)) { perror("call"); return 1; }
        t[i] = now() - a;
        if (t[i] > 1000000) slow1++;
        if (t[i] > 10000000) slow10++;
        if (gap_us) nanosleep(&gap, NULL);
    }
    qsort(t, (size_t)count, sizeof *t, by_value);
    printf("%d calls at priority %d: %d took over 1 ms, %d over 10 ms\n", count, prio, slow1, slow10);
    printf("fastest %s, ", shown(t[0]));
    printf("middle %s, ", shown(t[count / 2]));
    printf("99 in 100 within %s\n", shown(t[count * 99 / 100]));
    printf("slowest %s\n", shown(t[count - 1]));
    if (bands) {
        static const struct { const char *name; uint64_t ns; } band[] = {
            { "0.25 ms", 250000 }, { "0.5 ms", 500000 }, { "1 ms", 1000000 }, { "2 ms", 2000000 }, { "5 ms", 5000000 },
            { "10 ms", 10000000 }, { "100 ms", 100000000 }, { "1 s", 1000000000 } };
        int b, from = 0;

        printf("999 in 1,000 within %s, ", shown(t[(long)count * 999 / 1000]));
        printf("9,999 in 10,000 within %s, ", shown(t[(long)count * 9999 / 10000]));
        printf("99,999 in 100,000 within %s\n", shown(t[(long)count * 99999 / 100000]));
        for (b = 0; b < (int)(sizeof band / sizeof band[0]); b++) {
            for (i = from; i < count && t[i] <= band[b].ns; i++);
            printf("up to %s: %d\n", band[b].name, i - from);
            from = i;
        }
        printf("over 1 s: %d\n", count - from);
    }
    return 0;
}
