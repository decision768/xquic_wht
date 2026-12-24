/* Deterministic sender tests. No board, server or network required. */
#include "../demo/video_source.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <string.h>

static uint64_t clock_value;
static uint64_t now(void) { return clock_value; }
static uint64_t wall(void) { return now() + 1000000000000000ULL; }
static void wait_until(uint64_t t) { if (clock_value < t) clock_value = t; }

static uint64_t be(const unsigned char *p, unsigned n)
{
    uint64_t v = 0;
    while (n--) v = (v << 8) | *p++;
    return v;
}

typedef struct {
    video_source_t *source;
    video_run_t *run;
    uint64_t blocked_until, bytes, samples;
    unsigned next, frames, remaining;
    int fatal;
} sink_t;

static int sample(void *ctx, uint64_t elapsed, unsigned queued)
{
    sink_t *s = ctx;
    assert(queued <= s->run->capacity);
    assert(elapsed == now() - s->run->origin_us);
    ++s->samples;
    return 0;
}

static int receive(void *ctx, const unsigned char *p, size_t len, size_t *accepted)
{
    sink_t *s = ctx;
    if (now() < s->blocked_until) return EAGAIN;
    if (!s->remaining) {
        assert(len >= VIDEO_HEADER && !memcmp(p, "VDO1", 4));
        unsigned id = (unsigned)be(p + 8, 4);
        unsigned local = id % VIDEO_FRAMES;
        assert(id >= s->next);
        if (!s->blocked_until) assert(id == s->next);
        assert(be(p+4, 4) == s->source->index[local].length);
        assert(len == VIDEO_HEADER + be(p+4, 4));
        assert(be(p+12, 4) == s->run->planned);
        assert(be(p+16, 2) == s->source->height && p[18] == VIDEO_FPS);
        assert(p[19] == (id % VIDEO_FPS == 0));
        assert(be(p+20, 4) == id / VIDEO_FRAMES);
        assert(be(p+24, 8) == (uint64_t)id * 3000);
        assert(be(p+32, 8) == s->run->origin_us + (uint64_t)id * 1000000 / VIDEO_FPS);
        assert(be(p+40, 8) >= be(p+32, 8));
        assert(be(p+48, 8) == be(p+40, 8) + 1000000000000000ULL);
        assert(p[VIDEO_HEADER] == 0x47);
        s->remaining = (unsigned)len;
        s->next = id + 1;
        ++s->frames;
    }
    /* Includes retries and delayed frames. Never refresh from submit time. */
    assert(s->run->deadline_us == 1000000000000000ULL + s->run->origin_us
        + (uint64_t)(s->next - 1) * 1000000 / VIDEO_FPS + 200000);
    assert(s->remaining == len);
    *accepted = len > 4093 ? 4093 : len;
    s->remaining -= (unsigned)*accepted;
    s->bytes += *accepted;
    if (s->fatal) return EPIPE;
    return s->remaining ? EAGAIN : 0;
}

static void exercise(video_source_t *src, unsigned planned, unsigned stall_ms,
                     int expected)
{
    clock_value = 5000000;
    video_run_t run = {.frame_ms = 200, .planned = planned, .capacity = 2, .timeout_ms = 500,
                       .log = NULL};
#ifdef _WIN32
    run.log = fopen("NUL", "w");
#else
    run.log = tmpfile();
#endif
    assert(run.log);
    sink_t s = {.source = src, .run = &run, .fatal = expected == EPIPE};
    if (stall_ms) s.blocked_until = now() + stall_ms * 1000;
    video_io_t io = {&s, now, wall, wait_until, receive, sample};
    assert(video_send(src, &run, &io) == expected);
    assert(s.bytes == run.accepted && s.samples > 0);
    if (!expected) {
        assert(!s.remaining && run.sent == s.frames && run.retries);
        assert(run.sent + run.dropped == planned);
        assert(run.accepted == run.payload_bytes + run.sent * VIDEO_HEADER);
        assert(run.dropped == (stall_ms ? 5u : 0u));
        assert(run.peak == (stall_ms ? 2u : 1u));
        assert(s.next == planned);
        assert(now() == run.origin_us + (planned - 1ULL) * 1000000 / VIDEO_FPS);
    } else if (expected == ETIMEDOUT) {
        assert(!run.sent && now() == run.origin_us + 500000);
    } else {
        assert(run.accepted == 4093 && !run.sent);
    }
    fclose(run.log);
}

#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

static uint64_t real_now(void)
{
#ifdef _WIN32
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (uint64_t)(t.QuadPart / f.QuadPart) * 1000000
        + (uint64_t)(t.QuadPart % f.QuadPart) * 1000000 / f.QuadPart;
#else
    struct timespec t;
    assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
#endif
}

static void real_wait(uint64_t deadline)
{
#ifdef _WIN32
    uint64_t current;
    while ((current = real_now()) < deadline)
        Sleep((DWORD)((deadline-current+999) / 1000));
#else
    struct timespec ts = {(time_t)(deadline/1000000), (long)(deadline%1000000)*1000};
    int rc;
    do { rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL); }
    while (rc == EINTR);
    assert(!rc);
#endif
}

static int discard(void *ctx, const unsigned char *p, size_t len, size_t *accepted)
{
    uint64_t *max_late = ctx;
    uint64_t scheduled = be(p+32, 8), submit = be(p+40, 8);
    assert(submit >= scheduled);
    if (*max_late < submit - scheduled) *max_late = submit - scheduled;
    *accepted = len;
    return 0;
}

static int no_sample(void *ctx, uint64_t elapsed, unsigned queued)
{
    (void)ctx;
    (void)elapsed;
    (void)queued;
    return 0;
}

static void realtime(video_source_t *src, const char *log)
{
    uint64_t max_late = 0;
    video_run_t r = {.planned = 61 * VIDEO_FPS, .capacity = 30, .timeout_ms = 1000};
    r.log = fopen(log, "wx");
    assert(r.log);
    video_io_t io = {&max_late, real_now, real_now, real_wait, discard, no_sample};
    assert(video_send(src, &r, &io) == 0);
    assert(r.sent == r.planned && r.dropped == 0);
    printf("realtime: %u frames, %llu us elapsed, %llu us max lateness\n",
           r.sent, (unsigned long long)(real_now() - r.origin_us), (unsigned long long)max_late);
    assert(fclose(r.log) == 0);
}

typedef struct {
    uint64_t bytes, delivered, finish[450], ends[450];
    unsigned count, popped, slow, partial;
} link_timing_t;

static int pace_write(void *ctx, const unsigned char *p, size_t n, size_t *accepted)
{
    link_timing_t *link = ctx;
    (void)p;
    if (link->slow && !link->count) clock_value += 110000;
    if (link->partial && !link->count && !link->bytes) {
        *accepted = link->bytes = 1;
        clock_value += 200000;
        return EAGAIN;
    }
    unsigned i = link->count++;
    assert(i < 450);
    uint64_t begin = i && link->finish[i-1] > now() ? link->finish[i-1] : now();
    link->finish[i] = begin + (n*8 + 4)/5; /* Simulated 5 Mbps. */
    link->ends[i] = link->bytes += n;
    *accepted = n;
    return 0;
}

static int pace_delivery(void *ctx, uint64_t *offset)
{
    link_timing_t *link = ctx;
    while (link->popped < link->count && link->finish[link->popped] <= now())
        link->delivered = link->ends[link->popped++];
    *offset = link->delivered;
    return 0;
}

static int predict_miss(void *ctx, uint64_t left, size_t bytes)
{
    (void)ctx;
    assert(bytes > VIDEO_HEADER && left <= 200000);
    return 1;
}

/* The first miss clears after one hold. The API then takes zero bytes
 * until after the target, while the ordinary backlog still permits a send. */
static unsigned prediction_calls, zero_writes;

static int transient_miss(void *ctx, uint64_t left, size_t bytes)
{
    link_timing_t *link = ctx;
    (void)bytes;
    return link->count && (++prediction_calls == 1 || !left);
}

static int busy_write(void *ctx, const unsigned char *p, size_t n, size_t *accepted)
{
    if (((link_timing_t *)ctx)->count && zero_writes++ < 211) {
        *accepted = 0;
        return EAGAIN;
    }
    return pace_write(ctx, p, n, accepted);
}

static void timing_cases(video_source_t *src)
{
    FILE *log = tmpfile();
    assert(log);
    link_timing_t link = {.slow=1};
    video_io_t io = {&link, now, wall, wait_until, pace_write, no_sample};
    video_run_t r = {.planned=5, .capacity=1, .timeout_ms=500, .log=log};
    assert(!video_send(src, &r, &io));
    assert(r.sent == 2 && r.dropped == 3 && !r.expired);
    link = (link_timing_t){.partial=1};
    r = (video_run_t){.planned=31, .capacity=30, .timeout_ms=500, .log=log,
                      .prediction_ms=200, .too_late=predict_miss};
    assert(!video_send(src, &r, &io));
    assert(r.predicted == 29 && r.holds == 29 && r.protected_frames == 2);
    assert(r.sent == 2 && r.accepted == link.bytes && r.dropped_bytes && !r.expired);
    link = (link_timing_t){0};
    io.write = busy_write;
    r = (video_run_t){.planned=2, .capacity=30, .timeout_ms=500, .log=log,
                      .prediction_ms=200, .too_late=transient_miss,
                      .backlog_ms=500, .delivery=pace_delivery};
    assert(!video_send(src, &r, &io));
    assert(r.sent == 1 && r.holds == 1 && r.predicted == 1 && !r.expired);
    assert(zero_writes && zero_writes < 211 && link.count == 1 && r.accepted == link.bytes);
    io.write = pace_write;
    link = (link_timing_t){.partial=1};
    r = (video_run_t){.planned=8, .capacity=30, .timeout_ms=500, .log=log,
                      .backlog_ms=100, .delivery=pace_delivery};
    assert(!video_send(src, &r, &io));
    assert(r.sent > 0 && r.expired > 0 && r.accepted == link.bytes);
    assert(r.accepted == r.payload_bytes + r.sent * VIDEO_HEADER);
    link = (link_timing_t){0};
    r = (video_run_t){.planned=450, .capacity=30, .timeout_ms=500, .log=log,
                      .backlog_ms=500, .delivery=pace_delivery};
    assert(!video_send(src, &r, &io));
    assert(link.count > 0);
    uint64_t finish = link.finish[link.count-1];
    uint64_t tail = finish > now() ? finish - now() : 0;
    printf("5 Mbps: sent=%u expired=%u peak=%u drain=%llu us\n",
           r.sent, r.expired, r.inflight_peak, (unsigned long long)tail);
    assert(r.sent + r.expired == 450 && r.sent > 15 && r.expired > 0);
    assert(r.inflight_peak <= 15 && tail < 5000000);
    fclose(log);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "output/video";
    const char *profiles[] = {"1080p", "2k", "4k"};
    video_source_t source;
    assert(video_source_open(&source, dir, "../bad") == EINVAL);
    for (unsigned i = 0; i < 3; ++i) {
        assert(video_source_open(&source, dir, profiles[i]) == 0);
        if (i == 0) timing_cases(&source);
        exercise(&source, VIDEO_FRAMES * 3, 0, 0);
        exercise(&source, VIDEO_FPS, 210, 0);
        exercise(&source, VIDEO_FPS, 600, ETIMEDOUT);
        exercise(&source, VIDEO_FPS, 0, EPIPE);
        if (i == 2 && argc == 3) realtime(&source, argv[2]);
        fclose(source.ts);
        printf("%s: 5400 frames, partial writes, overload, timeout, fatal error OK\n",
               profiles[i]);
    }
    return 0;
}
