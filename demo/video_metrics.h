#ifndef NETINS_VIDEO_METRICS_H
#define NETINS_VIDEO_METRICS_H

#include <inttypes.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/timex.h>
#include <time.h>

/* Read only. modes=0 never sets either clock. Limit measurement skew by
 * bracketing the realtime read with two monotonic timestamps. */
static uint64_t
video_time_us(struct timespec t)
{
    return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static int
video_endpoint_sample(FILE *log, const char *stage)
{
    struct timex tx = {0};
    struct timespec before, real, after;
    struct rusage ru;
    int state = adjtimex(&tx);
    int synced = state >= 0 && state != TIME_ERROR && !(tx.status & STA_UNSYNC)
        && tx.maxerror >= 0;
    if (getrusage(RUSAGE_SELF, &ru)
        || clock_gettime(CLOCK_MONOTONIC, &before)
        || clock_gettime(CLOCK_REALTIME, &real)
        || clock_gettime(CLOCK_MONOTONIC, &after)) return -1;
    uint64_t first = video_time_us(before);
    uint64_t span = video_time_us(after) - first;
    uint64_t cpu = ((uint64_t)ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000
        + ru.ru_utime.tv_usec + ru.ru_stime.tv_usec;
    fprintf(log, "%s,%" PRIu64 ",%" PRIu64 ",%d,%d,%" PRId64 ",%" PRIu64
            ",%" PRIu64 ",%ld\n", stage, first + span/2, video_time_us(real),
            synced, state, (int64_t)tx.maxerror, span, cpu, (long)ru.ru_maxrss);
    return fflush(log) || ferror(log) ? -1 : 0;
}

static int
video_endpoint_start(FILE *log)
{
    fprintf(log, "stage,mono_us,unix_us,synced,clock_state,max_error_us,"
            "read_span_us,cpu_us,max_rss_kib\n");
    return video_endpoint_sample(log, "start");
}
#endif
