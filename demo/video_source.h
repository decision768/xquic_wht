#ifndef NETINS_VIDEO_SOURCE_H
#define NETINS_VIDEO_SOURCE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define VIDEO_FPS 30u
#define VIDEO_FRAMES (60u * VIDEO_FPS)
#define VIDEO_MAX_QUEUE 300u
#define VIDEO_HEADER 56u
#define VIDEO_MAX_PAYLOAD (4u * 1024u * 1024u)

typedef struct {
    uint32_t offset, length;
} video_entry_t;

typedef struct {
    FILE *ts;
    video_entry_t index[VIDEO_FRAMES];
    uint32_t largest;
    unsigned height;
} video_source_t;

typedef struct {
    uint32_t planned, capacity, timeout_ms;
    uint32_t generated, sent, dropped, peak;
    uint32_t backlog_ms, expired, inflight_peak;
    int (*delivery)(void *ctx, uint64_t *ordered_bytes);
    uint64_t payload_bytes, accepted, retries, origin_us;
    FILE *log;
    uint32_t frame_ms;
    uint32_t prediction_ms, predicted, holds, protected_frames;
    uint64_t dropped_bytes;
    /* Unknown capacity or insufficient samples should return false. */
    int (*too_late)(void *ctx, uint64_t remaining_us, size_t bytes);
    uint64_t deadline_us; /* Unix time of planned generation + frame budget */
} video_run_t;

/* All calls run serially. write returns 0, EAGAIN or a fatal errno;
 * accepted is meaningful even on error. Clocks are in microseconds. */
typedef struct {
    void *ctx;
    uint64_t (*now)(void);
    uint64_t (*wall)(void);
    void (*wait_until)(uint64_t deadline);
    int (*write)(void *, const unsigned char *, size_t, size_t *);
    int (*sample)(void *, uint64_t elapsed, unsigned queued);
} video_io_t;

int video_source_open(video_source_t *source, const char *dir, const char *profile);
int video_send(video_source_t *source, video_run_t *run, const video_io_t *io);

#endif
