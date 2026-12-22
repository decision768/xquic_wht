#include "video_playback.h"

#include <inttypes.h>
#include <string.h>

static int
fail(video_player_t *p, const char *reason)
{
    p->error = reason;
    return -1;
}

static uint64_t
be(const unsigned char *s, unsigned len)
{
    uint64_t value = 0;
    while (len--) value = (value << 8) | *s++;
    return value;
}

static uint64_t
media_time(unsigned id)
{
    return (uint64_t)id * 1000000 / VIDEO_FPS;
}

static unsigned
frames(unsigned ms)
{
    return (ms * VIDEO_FPS + 999) / 1000;
}

int
video_player_init(video_player_t *p, video_buffer_config_t c, video_logs_t logs)
{
    memset(p, 0, sizeof(*p));
    if (!c.startup_ms || !c.resume_ms || !c.stall_ms || c.max_ms > 30000
        || c.startup_ms > c.max_ms || c.resume_ms > c.max_ms
        || frames(c.max_ms) > VIDEO_BUFFER_LIMIT)
        return fail(p, "invalid buffer thresholds");
    p->config = c;
    p->logs = logs;
    p->initial = frames(c.startup_ms);
    p->recovery = frames(c.resume_ms);
    p->capacity = frames(c.max_ms);
    if (logs.receive) fprintf(logs.receive, "frame_id,pts_90k,keyframe,ts_bytes,"
        "scheduled_us,submit_us,submit_unix_us,receive_us,receive_unix_us,status\n");
    if (logs.play) fprintf(logs.play, "frame_id,play_us,status,buffer_frames,decodable\n");
    if (logs.buffer) fprintf(logs.buffer, "sample_us,frames,buffer_us,state\n");
    if (logs.events) fprintf(logs.events, "start_us,end_us,duration_us,is_stall\n");
    return 0;
}

static int
parse_header(video_player_t *p)
{
    const unsigned char *h = p->header;
    unsigned length = (unsigned)be(h+4, 4), id = (unsigned)be(h+8, 4);
    unsigned total = (unsigned)be(h+12, 4), height = (unsigned)be(h+16, 2);
    uint64_t due = be(h+32, 8);
    if (memcmp(h, "VDO1", 4) || !length || length > VIDEO_MAX_PAYLOAD || length % 188
        || total > 86400u * VIDEO_FPS || id >= total || id < p->seen
        || (height != 1080 && height != 1440 && height != 2160)
        || h[18] != VIDEO_FPS || h[19] != (id % VIDEO_FPS == 0)
        || be(h+20, 4) != id / VIDEO_FRAMES || be(h+24, 8) != (uint64_t)id * 3000
        || due < media_time(id) || be(h+40, 8) < due)
        return fail(p, "invalid VDO1 header or frame sequence");
    if (p->received && (p->planned != total || p->height != height
        || p->origin != due - media_time(id)))
        return fail(p, "video metadata changed during session");
    p->planned = total;
    p->height = height;
    p->origin = due - media_time(id);
    p->length = length;
    p->id = id;
    return 0;
}

/* The virtual clock has no wall-clock sleep. Sample the depth immediately
 * before events at the same time. Never subtract clocks on different hosts. */
static void
sample_until(video_player_t *p, uint64_t limit)
{
    while (p->sample_at <= limit) {
        if (p->logs.buffer)
            fprintf(p->logs.buffer, "%" PRIu64 ",%u,%" PRIu64 ",%s\n",
                    p->sample_at, p->count, media_time(p->count),
                    !p->started ? "startup" : p->waiting ? "waiting" : "playing");
        ++p->samples;
        p->sum_depth += p->count;
        p->sample_at += 100000;
    }
}

static void
resume(video_player_t *p, uint64_t now)
{
    if (!p->started) {
        p->started = 1;
        p->start = now;
        return;
    }
    uint64_t duration = now - p->wait_at;
    int stall = duration >= (uint64_t)p->config.stall_ms * 1000;
    if (p->logs.events)
        fprintf(p->logs.events, "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%d\n",
                p->wait_at, now, duration, stall);
    p->wait_us += duration;
    if (stall) {
        ++p->stalls;
        p->stall_us += duration;
        if (duration > p->max_stall) p->max_stall = duration;
    }
    p->waiting = 0;
}

/* seen is one past the highest complete ID. In an ordered byte stream a
 * hole below it is permanent. Preserve that slot, but never wait for it. */
static void
advance(video_player_t *p, uint64_t until, int drain)
{
    while (p->started && !p->waiting && p->next < p->planned) {
        uint64_t tick = p->start + media_time(p->next) + p->wait_us;
        /* At equal times consume an already buffered slot first. If the
         * incoming frame itself is due, let it arrive before testing for a stall. */
        if (!drain && (tick > until || (tick == until && p->next >= p->seen))) break;
        sample_until(p, tick);
        if (!drain && p->next >= p->seen) {
            p->waiting = 1;
            p->wait_at = tick;
            ++p->underflows;
            break;
        }
        int present = p->count && p->queue[p->head].id == p->next;
        if (present) {
            p->queue_time += tick - p->queue[p->head].arrived;
            ++p->played;
            p->head = (p->head + 1) % p->capacity;
            --p->count;
        }
        /* Synthetic source has a closed GOP every second. Preserve the
         * original transport slot counts; estimate I-frame dependency separately. */
        if (p->next % VIDEO_FPS == 0) {
            if (!present) {
                ++p->missing_keys;
                if (!p->recovering) p->recovery_start = tick;
                p->recovering = 1;
            } else if (p->recovering) {
                uint64_t elapsed = tick - p->recovery_start;
                ++p->recoveries;
                p->recovery_total_us += elapsed;
                if (elapsed > p->recovery_max_us) p->recovery_max_us = elapsed;
                p->recovering = 0;
            }
        }
        if (present && p->recovering) ++p->dependency_lost;
        if (p->logs.play)
            fprintf(p->logs.play, "%u,%" PRIu64 ",%s,%u,%u\n",
                    p->next, tick, present ? "played" : "missing", p->count,
                    (unsigned)(present && !p->recovering));
        ++p->next;
    }
    if (!drain) sample_until(p, until);
}

static void
complete_frame(video_player_t *p, uint64_t now, uint64_t wall)
{
    const unsigned char *h = p->header;
    if (!p->received) p->first_frame = now;
    p->last_arrival = now;
    ++p->received;
    p->ts_bytes += p->length;
    advance(p, now, 0);
    p->seen = p->id + 1;
    int full = p->count == p->capacity;
    if (full) {
        ++p->overflow;
    } else {
        unsigned i = (p->head + p->count) % p->capacity;
        p->queue[i] = (video_slot_t){p->id, now};
        ++p->count;
        if (p->peak < p->count) p->peak = p->count;
    }
    if ((!p->started && p->count >= p->initial)
        || (p->waiting && p->count >= p->recovery))
        resume(p, now);
    int late = p->started && now > p->start + media_time(p->id);
    if (late) ++p->late;
    if (p->logs.receive)
        fprintf(p->logs.receive, "%u,%" PRIu64 ",%u,%u,%" PRIu64 ",%" PRIu64
                ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%s\n",
                p->id, be(h+24, 8), (unsigned)h[19], p->length, be(h+32, 8),
                be(h+40, 8), be(h+48, 8), now, wall,
                full ? "overflow" : late ? "late" : "buffered");
}

int
video_player_feed(video_player_t *p, const unsigned char *data, size_t len,
                  uint64_t offset, uint64_t now, uint64_t wall)
{
    if (p->error) return -1;
    if (p->ended || offset != p->offset || now < p->last_arrival)
        return fail(p, "invalid callback order");
    if (!len) return 0;
    if (!p->offset) p->first_byte = p->sample_at = now;
    p->offset += len;
    while (len) {
        if (p->header_used < VIDEO_HEADER) {
            size_t n = VIDEO_HEADER - p->header_used;
            if (n > len) n = len;
            memcpy(p->header + p->header_used, data, n);
            p->header_used += n;
            data += n;
            len -= n;
            if (p->header_used < VIDEO_HEADER) break;
            if (parse_header(p)) return -1;
        }
        size_t n = p->length - p->payload_used;
        if (n > len) n = len;
        for (size_t i = (188 - p->payload_used % 188) % 188; i < n; i += 188)
            if (data[i] != 0x47) return fail(p, "bad TS sync");
        p->payload_used += n;
        data += n;
        len -= n;
        if (p->payload_used == p->length) {
            complete_frame(p, now, wall);
            p->header_used = p->payload_used = 0;
        }
    }
    return 0;
}

int
video_player_finish(video_player_t *p)
{
    if (p->error) return -1;
    if (p->ended || !p->received || p->header_used)
        return fail(p, "empty, truncated or already finished stream");
    p->ended = 1;
    /* FIN relaxes thresholds for a short tail. Do not charge receipt latency. */
    if (!p->started || p->waiting) resume(p, p->last_arrival);
    advance(p, 0, 1);
    if (p->count || p->played + p->overflow != p->received)
        return fail(p, "frame accounting error");
    return 0;
}

int
video_player_report(const video_player_t *p, FILE *out)
{
    if (p->error || !p->ended) return -1;
    uint64_t observation = media_time(p->planned) + p->wait_us;
    unsigned keys = (p->planned + VIDEO_FPS - 1) / VIDEO_FPS;
    unsigned decodable = p->played - p->dependency_lost;
    int rc = fprintf(out,
        "{\n  \"mode\": \"virtual_playback\", \"height\": %u, \"fps\": %u,\n"
        "  \"buffer_ms\": %u, \"resume_ms\": %u, \"stall_threshold_ms\": %u, \"max_buffer_ms\": %u,\n"
        "  \"planned\": %u, \"received\": %u, \"played\": %u, \"source_missing\": %u,\n"
        "  \"missing_keyframes\": %u, \"keyframe_loss_ratio\": %.9f,\n"
        "  \"dependency_lost\": %u, \"decodable_frames\": %u, \"decodable_fps\": %.6f,\n"
        "  \"keyframe_recoveries\": %u, \"keyframe_recovery_total_us\": %" PRIu64 ",\n"
        "  \"keyframe_recovery_max_us\": %" PRIu64 ", \"awaiting_keyframe\": %u,\n"
        "  \"overflow\": %u, \"late\": %u, \"ts_bytes\": %" PRIu64 ", \"stream_bytes\": %" PRIu64 ",\n"
        "  \"startup_us\": %" PRIu64 ", \"first_frame_us\": %" PRIu64 ", \"play_start_us\": %" PRIu64 ",\n"
        "  \"observation_us\": %" PRIu64 ", \"effective_fps\": %.6f,\n"
        "  \"underflows\": %u, \"wait_us\": %" PRIu64 ", \"stalls\": %u, \"stall_us\": %" PRIu64 ",\n"
        "  \"max_stall_us\": %" PRIu64 ", \"stall_ratio\": %.9f,\n"
        "  \"peak_frames\": %u, \"mean_buffer_ms\": %.3f, \"mean_queue_ms\": %.3f\n}\n",
        p->height, VIDEO_FPS, p->config.startup_ms, p->config.resume_ms,
        p->config.stall_ms, p->config.max_ms, p->planned, p->received, p->played,
        p->planned - p->received, p->missing_keys, (double)p->missing_keys / keys,
        p->dependency_lost, decodable, decodable * 1e6 / observation,
        p->recoveries, p->recovery_total_us, p->recovery_max_us, p->recovering,
        p->overflow, p->late, p->ts_bytes, p->offset,
        p->start - p->first_byte, p->first_frame, p->start, observation,
        p->played * 1e6 / observation, p->underflows, p->wait_us, p->stalls, p->stall_us,
        p->max_stall, (double)p->stall_us / observation, p->peak,
        p->sum_depth * 1000.0 / VIDEO_FPS / p->samples,
        p->queue_time / 1000.0 / p->played);
    return rc < 0 ? -1 : 0;
}
