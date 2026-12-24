#include "video_source.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static int
parse_row(char *line, uint32_t *fields)
{
    for (unsigned i = 0; i < 5; ++i) {
        char *end;
        if (*line < '0' || *line > '9') return -1;
        errno = 0;
        unsigned long value = strtoul(line, &end, 10);
        if (errno || value > UINT32_MAX) return -1;
        fields[i] = (uint32_t)value;
        if (i == 4) return end[strspn(end, "\r\n")] ? -1 : 0;
        if (*end != ',') return -1;
        line = end + 1;
    }
    return -1;
}

int
video_source_open(video_source_t *s, const char *dir, const char *profile)
{
    char path[1024], line[160];
    memset(s, 0, sizeof(*s));
    if (!strcmp(profile, "1080p")) s->height = 1080;
    else if (!strcmp(profile, "2k")) s->height = 1440;
    else if (!strcmp(profile, "4k")) s->height = 2160;
    else return EINVAL;

    int n = snprintf(path, sizeof(path), "%s/%s.idx", dir, profile);
    if (n < 0 || (size_t)n >= sizeof(path)) return ENAMETOOLONG;
    FILE *idx = fopen(path, "rb");
    if (!idx) return errno;
    uint64_t end = 0;
    if (!fgets(line, sizeof(line), idx)) goto invalid;
    line[strcspn(line, "\r\n")] = 0;
    if (strcmp(line, "frame_id,offset_bytes,length_bytes,pts_90k,keyframe")) goto invalid;
    for (unsigned i = 0; i < VIDEO_FRAMES; ++i) {
        uint32_t f[5];
        if (!fgets(line, sizeof(line), idx) || parse_row(line, f)
            || f[0] != i || f[1] != end || !f[2] || f[2] % 188
            || f[2] > VIDEO_MAX_PAYLOAD || f[3] != i * 3000
            || f[4] != (i % VIDEO_FPS == 0)) goto invalid;
        s->index[i] = (video_entry_t){f[1], f[2]};
        if (s->largest < f[2]) s->largest = f[2];
        end += f[2];
        if (end > INT32_MAX) goto invalid;
    }
    if (fgetc(idx) != EOF || ferror(idx)) goto invalid;
    fclose(idx);
    strcpy(path + n - 3, "ts");
    FILE *ts = fopen(path, "rb");
    if (!ts) return errno;
    if (fseek(ts, 0, SEEK_END) || ftell(ts) != (long)end) {
        fclose(ts);
        return EINVAL;
    }
    s->ts = ts;
    return 0;
invalid:
    fclose(idx);
    return EINVAL;
}

static void
put_be(unsigned char *p, uint64_t value, unsigned count)
{
    while (count) {
        p[--count] = (unsigned char)value;
        value >>= 8;
    }
}

static uint64_t
due(uint32_t id)
{
    return (uint64_t)id * 1000000 / VIDEO_FPS;
}

/* VDO1: one self-delimiting record per frame. No native struct padding.
 * Network order. The TS timestamps wrap at each replay, the outer PTS does not. */
static void
header(unsigned char *p, const video_source_t *s, const video_run_t *r,
       uint32_t id, uint32_t bytes, uint64_t submit, uint64_t wall)
{
    memcpy(p, "VDO1", 4);
    put_be(p + 4, bytes, 4);
    put_be(p + 8, id, 4);
    put_be(p + 12, r->planned, 4);
    put_be(p + 16, s->height, 2);
    p[18] = VIDEO_FPS;
    p[19] = (id % VIDEO_FPS == 0);
    put_be(p + 20, id / VIDEO_FRAMES, 4);
    put_be(p + 24, (uint64_t)id * 3000, 8);
    put_be(p + 32, r->origin_us + due(id), 8);
    put_be(p + 40, submit, 8);
    put_be(p + 48, wall, 8);
}

typedef struct {
    uint32_t id;
    uint64_t end;
} outstanding_t;

static void
drop_frame(video_source_t *s, video_run_t *r, uint32_t id, int reason)
{
    ++r->dropped;
    r->expired += reason == 1;
    r->predicted += reason == 2;
    r->dropped_bytes += s->index[id % VIDEO_FRAMES].length;
    fprintf(r->log, "%u,%u,%" PRIu64 ",%u,%u,%" PRIu64 ",,,,dropped,%s\n",
            id, id / VIDEO_FRAMES, (uint64_t)id * 3000, (unsigned)(id % VIDEO_FPS == 0),
            s->index[id % VIDEO_FRAMES].length, r->origin_us + due(id),
            reason == 2 ? "predicted" : reason ? "expired" : "queue_full");
}

static void
enqueue_due(video_source_t *s, video_run_t *r, uint32_t *ids, uint32_t head,
            uint32_t *count, uint64_t elapsed)
{
    while (r->generated < r->planned && due(r->generated) <= elapsed) {
        uint32_t id = r->generated++;
        if (*count == r->capacity) {
            drop_frame(s, r, id, 0);
        } else {
            ids[(head + *count) % r->capacity] = id;
            if (++*count > r->peak) r->peak = *count;
        }
    }
}

static int
pump(video_source_t *s, video_run_t *r, const video_io_t *io, unsigned char *buf)
{
    /* Queue only frame IDs. The source is immutable and seekable. The head
     * remains reserved until its entire record is accepted, including retries. */
    uint32_t ids[VIDEO_MAX_QUEUE], head = 0, count = 0;
    outstanding_t pending[VIDEO_MAX_QUEUE];
    unsigned first = 0, inflight = 0;
    uint64_t acknowledged = 0, budget = (uint64_t)r->backlog_ms * 1000;
    unsigned window = (r->backlog_ms * VIDEO_FPS + 999) / 1000;
    size_t used = 0, length = 0;
    uint64_t sample_at = 0, submit = 0, wall = 0, progress = 0;
    fprintf(r->log, "frame_id,loop_id,pts_90k,keyframe,ts_bytes,scheduled_us,"
            "submit_us,submit_unix_us,accepted_us,status,drop_reason\n");
    r->origin_us = io->now();
    /* Mini uses xqc_now (Unix us), while pacing uses CLOCK_MONOTONIC.
     * Sample the epoch once, never restart the budget on a short write. */
    uint32_t held_id = UINT32_MAX;
    uint64_t epoch = r->frame_ms ? io->wall() : 0;
    r->deadline_us = 0;
    while (r->generated < r->planned || count) {
        uint64_t now = io->now(), elapsed = now - r->origin_us;
        enqueue_due(s, r, ids, head, &count, elapsed);
        if (elapsed >= sample_at) {
            if (io->sample(io->ctx, elapsed, count) || ferror(r->log)) return EIO;
            sample_at = (elapsed / 100000 + 1) * 100000;
        }
        uint64_t wake = r->origin_us + sample_at;
        if (r->generated < r->planned && due(r->generated) < sample_at)
            wake = r->origin_us + due(r->generated);
        if (!count) {
            io->wait_until(wake);
            continue;
        }
        uint32_t id = ids[head];
        /* Bound the entire unconfirmed media window, including QUIC, rather
         * than just bytes currently in the local Mini send queue. Never
         * abandon a VDO1 record once any of its bytes have been accepted. */
        if (budget && !used) {
            if (inflight) {
                uint64_t delivered;
                int rc = r->delivery(io->ctx, &delivered);
                if (rc) return rc;
                if (delivered < acknowledged || delivered > r->accepted) return EPROTO;
                acknowledged = delivered;
                while (inflight && pending[first].end <= delivered) {
                    first = (first + 1) % VIDEO_MAX_QUEUE;
                    --inflight;
                }
            }
            now = io->now();
            if (now - r->origin_us - due(id) >= budget) {
                enqueue_due(s, r, ids, head, &count, now - r->origin_us);
                drop_frame(s, r, id, 1);
                head = (head + 1) % r->capacity;
                --count;
                length = 0;
                continue;
            }
            if (inflight && (inflight >= window ||
                due(id) - due(pending[first].id) >= budget)) {
                io->wait_until(now + 1000 < wake ? now + 1000 : wake);
                continue;
            }
        }
        video_entry_t entry = s->index[id % VIDEO_FRAMES];
        /* A hold is allowed once. A zero-byte retry is still an unsent
         * record and must pass the deadline check again. */
        uint64_t prediction_end = r->origin_us + due(id) + (uint64_t)r->prediction_ms * 1000;
        int predictive = !used && r->too_late && id % VIDEO_FPS != 0;
        int miss = 0;
        if (!used && r->too_late && held_id != id) {
            now = io->now();
            if (now >= prediction_end ||
                r->too_late(io->ctx, prediction_end - now, VIDEO_HEADER + entry.length)) {
                held_id = id;
                if (!predictive) {
                    ++r->protected_frames;
                } else if (now < prediction_end) {
                    ++r->holds;
                    io->wait_until(now + 1000 < prediction_end ? now + 1000 : prediction_end);
                    now = io->now();
                    miss = now >= prediction_end ||
                        r->too_late(io->ctx, prediction_end - now, VIDEO_HEADER + entry.length);
                }
            }
        }
        if (predictive && io->now() >= prediction_end) miss = 1;
        if (!length && !miss) {
            if (fseek(s->ts, (long)entry.offset, SEEK_SET)
                || fread(buf + VIDEO_HEADER, 1, entry.length, s->ts) != entry.length)
                return EIO;
            for (size_t j = 0; j < entry.length; j += 188)
                if (buf[VIDEO_HEADER + j] != 0x47) return EINVAL;
            length = VIDEO_HEADER + entry.length;
            progress = submit = io->now();
            if (budget && submit - r->origin_us - due(id) >= budget) continue;
            wall = io->wall();
            header(buf, s, r, id, entry.length, submit, wall);
            if (r->frame_ms) {
                r->deadline_us = epoch + due(id) + (uint64_t)r->frame_ms * 1000;
            }
        }
        /* Reading the TS file or waiting for the API can itself consume
         * the remaining time. Never cut a partially accepted record. */
        if (miss || (predictive && io->now() >= prediction_end)) {
            enqueue_due(s, r, ids, head, &count, io->now() - r->origin_us);
            drop_frame(s, r, id, 2);
            head = (head + 1) % r->capacity;
            --count;
            length = 0;
            continue;
        }
        size_t accepted = 0;
        int rc = io->write(io->ctx, buf + used, length - used, &accepted);
        now = io->now();
        /* Account for frames generated during a slow last write while the
         * head still owns its slot. */
        enqueue_due(s, r, ids, head, &count, now - r->origin_us);
        if (accepted > length - used) return EIO;
        used += accepted;
        r->accepted += accepted;
        if (accepted) progress = now;
        if (rc && rc != EAGAIN) return rc;
        if (used < length) {
            if (now - progress >= (uint64_t)r->timeout_ms * 1000) return ETIMEDOUT;
            ++r->retries;
            if (!accepted) io->wait_until(now + 1000 < wake ? now + 1000 : wake);
            continue;
        }
        fprintf(r->log, "%u,%u,%" PRIu64 ",%u,%u,%" PRIu64 ",%" PRIu64
                ",%" PRIu64 ",%" PRIu64 ",accepted,\n",
                id, id / VIDEO_FRAMES, (uint64_t)id * 3000, (unsigned)buf[19],
                entry.length, r->origin_us + due(id), submit, wall, now);
        if (budget) {
            pending[(first + inflight) % VIDEO_MAX_QUEUE] = (outstanding_t){id, r->accepted};
            if (++inflight > r->inflight_peak) r->inflight_peak = inflight;
        }
        ++r->sent;
        r->payload_bytes += entry.length;
        head = (head + 1) % r->capacity;
        --count;
        length = used = 0;
    }
    return fflush(r->log) || ferror(r->log) ? EIO : 0;
}

int
video_send(video_source_t *s, video_run_t *r, const video_io_t *io)
{
    if (!r->capacity || r->capacity > VIDEO_MAX_QUEUE || !r->planned) return EINVAL;
    if (r->too_late && !r->prediction_ms) return EINVAL;
    if (r->backlog_ms && (!r->delivery || r->backlog_ms > 10000)) return EINVAL;
    unsigned char *buf = malloc(VIDEO_HEADER + s->largest);
    if (!buf) return ENOMEM;
    int result = pump(s, r, io, buf);
    free(buf);
    return result;
}
