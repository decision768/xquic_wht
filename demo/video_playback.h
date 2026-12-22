#ifndef NETINS_VIDEO_PLAYBACK_H
#define NETINS_VIDEO_PLAYBACK_H

#include "video_source.h"

/* All times are microseconds. Only the ordered delivery worker calls feed.
 * After joining the worker, the owner drains the virtual timeline and reports. */
#define VIDEO_BUFFER_LIMIT 900u

typedef struct {
    unsigned startup_ms, resume_ms, stall_ms, max_ms;
} video_buffer_config_t;

typedef struct {
    FILE *receive, *play, *buffer, *events;
} video_logs_t;

typedef struct {
    uint32_t id;
    uint64_t arrived;
} video_slot_t;

typedef struct {
    video_buffer_config_t config;
    video_logs_t logs;
    unsigned initial, recovery, capacity;
    unsigned char header[VIDEO_HEADER];
    size_t header_used, payload_used;
    unsigned length, id, planned, height, received, seen;
    uint64_t offset, ts_bytes, origin, first_byte, last_arrival, first_frame;
    video_slot_t queue[VIDEO_BUFFER_LIMIT];
    unsigned head, count, peak, next, played, overflow, late;
    unsigned started, waiting, ended, underflows, stalls, samples;
    unsigned missing_keys, dependency_lost, recovering, recoveries;
    uint64_t recovery_start, recovery_total_us, recovery_max_us;
    uint64_t queue_time, start, wait_at, wait_us, stall_us, max_stall, sample_at, sum_depth;
    const char *error;
} video_player_t;

int video_player_init(video_player_t *p, video_buffer_config_t config, video_logs_t logs);
int video_player_feed(video_player_t *p, const unsigned char *data, size_t len,
                      uint64_t offset, uint64_t now, uint64_t unix_us);
int video_player_finish(video_player_t *p);
int video_player_report(const video_player_t *p, FILE *out);

#endif
