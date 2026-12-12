/**
 * @file pdm_cpuload.c
 * @brief Test load for the real-time measurements: N threads that spin on the CPU
 *        (no system calls) at a chosen priority for a given time.
 *
 * Usage: pdm_cpuload [-t threads] [-p priority] [-s seconds]
 *   default: 4 threads, priority 10 (QNX's default user priority), 30 s
 */
#include <pthread.h>
#include <stdint.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile int s_run = 1;

static void *spin(void *arg)
{
    volatile unsigned long x = (unsigned long)(uintptr_t)arg;
    while (s_run) {
        x = x * 1103515245u + 12345u;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int threads = 4, prio = 10, secs = 30, opt;
    while ((opt = getopt(argc, argv, "t:p:s:")) != -1) {
        switch (opt) {
        case 't': threads = atoi(optarg); break;
        case 'p': prio = atoi(optarg); break;
        case 's': secs = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-t threads] [-p priority] [-s seconds]\n", argv[0]);
            return 2;
        }
    }
    if (threads < 1 || threads > 64) {
        threads = 4;
    }
    pthread_t t[64];
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_RR);
    struct sched_param sp = { .sched_priority = prio };
    pthread_attr_setschedparam(&a, &sp);
    for (int i = 0; i < threads; i++) {
        int err = pthread_create(&t[i], &a, spin, (void *)(uintptr_t)i);
        if (err != 0) {
            fprintf(stderr, "pthread_create: %s\n", strerror(err));
            return 1;
        }
    }
    printf("pdm_cpuload: %d spinning threads at SCHED_RR priority %d for %d s\n", threads, prio, secs);
    fflush(stdout);
    sleep((unsigned)secs);   /* the main thread keeps its own (default) priority */
    s_run = 0;
    for (int i = 0; i < threads; i++) {
        pthread_join(t[i], NULL);
    }
    return 0;
}
