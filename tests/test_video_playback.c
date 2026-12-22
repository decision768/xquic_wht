/* Offline sender -> VDO1 -> virtual playback regression tests. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../demo/video_playback.h"
#include <assert.h>
#include <errno.h>
#include <string.h>

static const video_buffer_config_t standard = {500, 200, 100, 3000};
static uint64_t clock_us;
static uint64_t now(void) { return clock_us; }
static uint64_t wall(void) { return now() + 1000000000000000ULL; }
static void wait_until(uint64_t t) { if (t > clock_us) clock_us = t; }

static FILE *sink(void)
{
#ifdef _WIN32
    return fopen("NUL", "w");
#else
    return tmpfile();
#endif
}

static int sample(void *ctx, uint64_t elapsed, unsigned queued)
{
    (void)ctx;
    (void)elapsed;
    (void)queued;
    return 0;
}

static int deliver(void *ctx, const unsigned char *p, size_t n, size_t *accepted)
{
    video_player_t *v = ctx;
    size_t chunk = n > 16381 ? 16381 : n;
    /* Split headers and TS packets, including just before a sync byte. */
    if (v->header_used < VIDEO_HEADER && chunk > 13) chunk = 13;
    assert(!video_player_feed(v, p, chunk, v->offset, now(), wall()));
    *accepted = chunk;
    return chunk == n ? 0 : EAGAIN;
}

static int delivered_offset(void *ctx, uint64_t *delivered)
{
    *delivered = ((video_player_t *)ctx)->offset;
    return 0;
}

static void end_to_end(const char *dir, const char *profile)
{
    video_source_t src;
    assert(!video_source_open(&src, dir, profile));
    video_player_t v;
    assert(!video_player_init(&v, standard, (video_logs_t){0}));
    video_io_t io = {&v, now, wall, wait_until, deliver, sample};
    video_run_t r = {.planned = VIDEO_FRAMES * 3, .capacity = 30,
                     .timeout_ms = 1000, .backlog_ms = 500,
                     .delivery = delivered_offset, .log = sink()};
    clock_us = 5000000;
    assert(r.log && !video_send(&src, &r, &io));
    assert(!video_player_finish(&v));
    assert(v.height == src.height && v.played == 5400 && v.received == r.sent);
    assert(!v.stalls && !v.underflows && !v.late && !v.overflow);
    assert(!v.missing_keys && !v.dependency_lost && r.inflight_peak == 1);
    assert(v.ts_bytes == r.payload_bytes && v.offset == r.accepted);
    assert(v.start - v.first_byte == 466666 && v.samples > 1800);
    printf("%s: ", profile);
    assert(!video_player_report(&v, stdout));
    fclose(src.ts);
    fclose(r.log);
}

static void put(unsigned char *p, unsigned n, uint64_t val)
{
    while (n) { p[--n] = (unsigned char)val; val >>= 8; }
}

#define RECORD (VIDEO_HEADER + 188)
static void make(unsigned char *p, unsigned id, unsigned planned)
{
    memset(p, 0, RECORD);
    memcpy(p, "VDO1", 4);
    put(p+4, 4, 188);
    put(p+8, 4, id);
    put(p+12, 4, planned);
    put(p+16, 2, 1080);
    p[18] = 30;
    p[19] = id % 30 == 0;
    put(p+24, 8, 3000 * id);
    put(p+32, 8, 1000000 * id / 30);
    put(p+40, 8, 1000000 * id / 30);
    p[VIDEO_HEADER] = 0x47;
}

static void frame(video_player_t *p, unsigned id, unsigned total, uint64_t time)
{
    unsigned char record[RECORD];
    make(record, id, total);
    assert(!video_player_feed(p, record, RECORD, p->offset, time, time));
}

static void verify_logs(void)
{
    /* Read back a small, hand-computable session including a stall and gap. */
    FILE *f[4];
    for (unsigned i = 0; i < 4; ++i) {
        f[i] = tmpfile();
        assert(f[i]);
    }
    video_player_t p;
    assert(!video_player_init(&p, (video_buffer_config_t){100, 50, 100, 200},
                              (video_logs_t){f[0], f[1], f[2], f[3]}));
    frame(&p, 0, 7, 0);
    frame(&p, 1, 7, 30000);
    frame(&p, 2, 7, 70000);
    frame(&p, 3, 7, 400000);
    frame(&p, 4, 7, 420000);
    frame(&p, 6, 7, 430000);
    assert(!video_player_finish(&p));
    unsigned lines[4] = {0}, missing = 0;
    char line[512];
    for (unsigned i = 0; i < 4; ++i) {
        rewind(f[i]);
        assert(fgets(line, sizeof(line), f[i]));
        while (fgets(line, sizeof(line), f[i])) {
            ++lines[i];
            if (i == 1 && strstr(line, ",missing,")) ++missing;
            if (i == 3) assert(strstr(line, "170000,420000,250000,1"));
        }
        fclose(f[i]);
    }
    assert(lines[0] == p.received && lines[1] == p.planned && missing == 1);
    assert(lines[2] == p.samples && lines[3] == p.underflows && p.stalls == 1);
}

static void keyframe_cases(void)
{
    video_player_t p;
    const video_buffer_config_t cfg = {1, 1, 100, 3000};
    assert(!video_player_init(&p, cfg, (video_logs_t){0}));
    for (unsigned i = 0; i < 93; ++i) {
        if (i != 30 && i != 60) frame(&p, i, 93, 0);
    }
    assert(!video_player_finish(&p));
    assert(p.played == 91 && p.missing_keys == 2 && p.dependency_lost == 58);
    assert(!p.recovering && p.recoveries == 1 && p.recovery_total_us == 2000000);
    assert(p.recovery_max_us == 2000000);
    assert(!video_player_init(&p, cfg, (video_logs_t){0}));
    frame(&p, 1, 3, 0);
    frame(&p, 2, 3, 0);
    assert(!video_player_finish(&p));
    assert(p.recovering && !p.recoveries && p.missing_keys == 1 && p.dependency_lost == 2);
    /* Capacity one: key 30 overflows but the next P frame is buffered. */
    assert(!video_player_init(&p, (video_buffer_config_t){1,1,100,33}, (video_logs_t){0}));
    frame(&p, 0, 32, 0);
    frame(&p, 1, 32, 0);
    frame(&p, 30, 32, 0);
    frame(&p, 31, 32, 34000);
    assert(!video_player_finish(&p));
    assert(p.overflow == 1 && p.missing_keys == 1 && p.dependency_lost == 1);
}

static void cases(void)
{
    video_player_t p;
    video_logs_t logs = {sink(), sink(), sink(), sink()};
    assert(logs.receive && logs.play && logs.buffer && logs.events);
    video_buffer_config_t cfg = {100, 50, 100, 200};
    assert(!video_player_init(&p, cfg, logs));
    /* 3 frames start at 70ms. Buffer runs dry at 170ms, resumes at 420ms. */
    frame(&p, 0, 6, 0);
    frame(&p, 1, 6, 30000);
    frame(&p, 2, 6, 70000);
    frame(&p, 3, 6, 400000);
    frame(&p, 4, 6, 420000);
    frame(&p, 5, 6, 430000);
    assert(!video_player_finish(&p));
    assert(p.stalls == 1 && p.stall_us == 250000 && p.max_stall == 250000);
    assert(p.underflows == 1 && p.played == 6 && p.late == 3);
    assert(!video_player_report(&p, stdout));
    assert(!video_player_init(&p, cfg, logs));
    frame(&p, 0, 4, 0);
    frame(&p, 1, 4, 0);
    frame(&p, 2, 4, 0);
    frame(&p, 3, 4, 150000);
    assert(!video_player_finish(&p));
    assert(!p.stalls && p.underflows == 1 && p.wait_us == 50000 && p.played == 4);

    /* Source gaps are known via ordered IDs and the final planned count. */
    assert(!video_player_init(&p, cfg, logs));
    frame(&p, 0, 5, 0);
    frame(&p, 2, 5, 1);
    assert(!video_player_finish(&p));
    assert(p.played == 2 && p.next == 5 && !p.stalls && !p.overflow);
    unsigned char batch[10 * RECORD];
    for (unsigned i = 0; i < 10; ++i) make(batch + RECORD * i, i, 10);
    assert(!video_player_init(&p, cfg, logs));
    assert(!video_player_feed(&p, batch, sizeof(batch), 0, 0, 0));
    assert(!video_player_finish(&p));
    assert(p.peak == 6 && p.overflow == 3 && p.played == 7);
    assert(!video_player_init(&p, cfg, logs));
    for (size_t i = 0; i < RECORD; ++i)
        assert(!video_player_feed(&p, batch+i, 1, i, 0, 0));
    assert(p.received == 1 && video_player_feed(&p, batch, RECORD, RECORD, 0, 0));
    for (unsigned i = 0; i < RECORD; ++i) {
        assert(!video_player_init(&p, cfg, logs));
        assert(!video_player_feed(&p, batch, i, 0, 0, 0));
        assert(video_player_finish(&p));
    }
    const unsigned bad_offsets[] = {0, 4, 8, 12, 16, 18, 19, 20, 24, 32, VIDEO_HEADER};
    for (size_t i = 0; i < sizeof(bad_offsets)/sizeof(bad_offsets[0]); ++i) {
        unsigned pos = bad_offsets[i];
        assert(!video_player_init(&p, cfg, logs));
        batch[pos] ^= 0x80;
        assert(video_player_feed(&p, batch, RECORD, 0, 0, 0));
        batch[pos] ^= 0x80;
    }
    assert(!video_player_init(&p, cfg, logs));
    assert(video_player_feed(&p, batch, 1, 3, 0, 0));
    cfg.max_ms = 99;
    assert(video_player_init(&p, cfg, logs));
    fclose(logs.receive);
    fclose(logs.play);
    fclose(logs.buffer);
    fclose(logs.events);
    puts("stall, short tail, gaps, overflow, fragmentation, corruption OK");
}

int main(int argc, char **argv)
{
    verify_logs();
    keyframe_cases();
    cases();
    const char *dir = argc > 1 ? argv[1] : "output/video";
    end_to_end(dir, "1080p");
    end_to_end(dir, "2k");
    end_to_end(dir, "4k");
    return 0;
}
