/*
 * Keeps CPUs busy, as a machine's own work would: hog <seconds> <priority> <threads>.
 * Prints how much processor time its threads got in those seconds, so the same run with something else on the
 * machine shows what that took from it.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static struct timespec until;

static void *spin(void *arg)
{
    struct timespec now, *got = arg;
    volatile unsigned long n = 0;

    do {
        while (++n % 100000);
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec < until.tv_sec || (now.tv_sec == until.tv_sec && now.tv_nsec < until.tv_nsec));
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, got);
    return NULL;
}

int main(int argc, char **argv)
{
    int threads = argc > 3 ? atoi(argv[3]) : 1, i;
    struct timespec got[64];
    pthread_t t[64];
    double all = 0;

    if (argc < 3 || threads > 64) return 2;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_sec += atoi(argv[1]);
    if (pthread_setschedprio(pthread_self(), atoi(argv[2]))) return 1;
    for (i = 0; i < threads; i++) pthread_create(&t[i], NULL, spin, &got[i]);
    for (i = 0; i < threads; i++) pthread_join(t[i], NULL);
    for (i = 0; i < threads; i++) all += (double)got[i].tv_sec + (double)got[i].tv_nsec / 1e9;
    printf("%s s of work at priority %s on %d threads: got %.2f of %d processor-seconds\n", argv[1], argv[2], threads, all, atoi(argv[1]) * threads);
    return 0;
}
