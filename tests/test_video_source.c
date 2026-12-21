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
    video_run_t run = {.planned = planned, .capacity = 2, .timeout_ms = 500,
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

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "output/video";
    const char *profiles[] = {"1080p", "2k", "4k"};
    video_source_t source;
    assert(video_source_open(&source, dir, "../bad") == EINVAL);
    for (unsigned i = 0; i < 3; ++i) {
        assert(video_source_open(&source, dir, profiles[i]) == 0);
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
