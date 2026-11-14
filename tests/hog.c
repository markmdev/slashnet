/* Keeps CPUs busy: hog <seconds> <priority> <threads>. */
#include <pthread.h>
#include <stdlib.h>
#include <time.h>

static time_t until;

static void *spin(void *arg)
{
    volatile unsigned long n = 0;
    (void)arg;
    while (time(NULL) < until) n++;
    return NULL;
}

int main(int argc, char **argv)
{
    int threads = argc > 3 ? atoi(argv[3]) : 1, i;
    pthread_t t[64];

    if (argc < 3 || threads > 64) return 2;
    until = time(NULL) + atoi(argv[1]);
    if (pthread_setschedprio(pthread_self(), atoi(argv[2]))) return 1;
    for (i = 0; i < threads; i++) pthread_create(&t[i], NULL, spin, NULL);
    for (i = 0; i < threads; i++) pthread_join(t[i], NULL);
    return 0;
}
