/* Single-session Linux POST benchmark. The callback only consumes VDO1
 * records. No GUI, decoder, payload storage or real-time playback sleeps. */
#include "video_playback.h"
#include "video_metrics.h"
#include <xquic/netins_udp.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

typedef struct {
    const char *ip, *out;
    unsigned port, timeout;
    video_buffer_config_t config;
} options_t;

static void
usage(void)
{
    fprintf(stderr, "netins_udp_video_server [--bind 0.0.0.0] [--port 18470]"
            " [--output NEW_DIR] [--buffer-ms 500] [--resume-ms 200]"
            " [--stall-ms 100] [--max-buffer-ms 3000] [--timeout-ms 0]\nDiagnostics: stream-packets-v1\n");
}

static int
parse(int argc, char **argv, options_t *o)
{
    *o = (options_t){"0.0.0.0", "video_results", 18470, 0, {500, 200, 100, 3000}};
    for (int i = 1; i < argc; i += 2) {
        const char *arg = argv[i], *v = argv[i+1];
        if (!v || !*v) return -1;
        if (!strcmp(arg, "--bind")) { o->ip = v; continue; }
        if (!strcmp(arg, "--output")) { o->out = v; continue; }
        char *end;
        errno = 0;
        unsigned long n = strtoul(v, &end, 10);
        if (*v < '0' || *v > '9' || errno || *end || n > UINT32_MAX) return -1;
        if (!strcmp(arg, "--timeout-ms")) o->timeout = (unsigned)n;
        else if (!n || n > 65535) return -1;
        else if (!strcmp(arg, "--port")) o->port = (unsigned)n;
        else if (!strcmp(arg, "--buffer-ms")) o->config.startup_ms = (unsigned)n;
        else if (!strcmp(arg, "--resume-ms")) o->config.resume_ms = (unsigned)n;
        else if (!strcmp(arg, "--stall-ms")) o->config.stall_ms = (unsigned)n;
        else if (!strcmp(arg, "--max-buffer-ms")) o->config.max_ms = (unsigned)n;
        else return -1;
    }
    return 0;
}

static uint64_t
micros(struct timespec ts)
{
    return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void
on_data(netins_udp_stream_t *stream, const void *data, size_t len,
        uint64_t offset, void *user)
{
    (void)stream;
    video_player_t *p = user;
    struct timespec mono, wall;
    if (clock_gettime(CLOCK_MONOTONIC, &mono) || clock_gettime(CLOCK_REALTIME, &wall)) {
        p->error = "clock_gettime failed";
        return;
    }
    video_player_feed(p, data, len, offset, micros(mono), micros(wall));
}

static int
serve(const options_t *o, video_player_t *p, FILE *endpoint, FILE *stats)
{
    int ok = 0, enabled = 1;
    netins_udp_t *conn = NULL;
    netins_udp_stream_t *stream = NULL;
    netins_udp_stream_config_t cfg = NETINS_UDP_STREAM_CONFIG_INITIALIZER;
    netins_udp_stream_result_t result = NETINS_UDP_STREAM_RESULT_INITIALIZER;
    cfg.direction = NETINS_UDP_STREAM_DIRECTION_CLIENT_TO_SERVER;
    cfg.on_data = on_data;
    cfg.user_data = p;
    if (netins_udp_init()) {
        perror("netins init");
        return -1;
    }
    netins_udp_t *server = netins_udp_new(NETINS_UDP_ROLE_SERVER);
    if (!server || netins_udp_set_opt(server, NETINS_UDP_OPT_STREAM_MODE,
                                     &enabled, sizeof(enabled))
        || netins_udp_listen(server, o->ip, (uint16_t)o->port)) {
        perror("video listen");
        goto done;
    }
    printf("[video_ready] listen=%s port=%u\n", o->ip, o->port);
    fflush(stdout);
    conn = netins_udp_accept(server);
    if (!conn || video_endpoint_start(endpoint)
        || netins_udp_stream_accept(conn, &cfg, &stream)) {
        perror("video accept");
        goto done;
    }
    if (netins_udp_stream_finish(stream, o->timeout, &result)) {
        perror("video finish");
        goto done;
    }
    netins_udp_stream_snapshot_t snap = NETINS_UDP_STREAM_SNAPSHOT_INITIALIZER;
    if (video_endpoint_sample(endpoint, "finish")
        || netins_udp_stream_get_snapshot(stream, &snap)) {
        perror("video final snapshot");
        goto done;
    }
    netins_udp_snapshot_t final = NETINS_UDP_SNAPSHOT_INITIALIZER;
    int have_packets = !netins_udp_get_snapshot(conn, &final) && final.packets.stream_received;
    fprintf(stats, "{\"packet_stats_valid\":%d,\"stream_received\":%" PRIu64
        ",\"stream_reordered\":%" PRIu64 ",", have_packets,
        final.packets.stream_received, final.packets.stream_reordered);
    fprintf(stats, "\"records\":%" PRIu64 ",\"buffer_high_water_bytes\":%" PRIu64
        ",\"valid\":%" PRIu64 ",\"blocked_records\":%" PRIu64
        ",\"wait_sum_us\":%" PRIu64 ",\"wait_max_us\":%" PRIu64 "}\n",
        snap.records_delivered, snap.reorder_high_water, snap.reserved[NETINS_UDP_REORDER_VALID],
        snap.reserved[NETINS_UDP_REORDER_WAIT_COUNT], snap.reserved[NETINS_UDP_REORDER_WAIT_SUM_US],
        snap.reserved[NETINS_UDP_REORDER_WAIT_MAX_US]);
    ok = 1;
done:
    /* close joins the delivery worker before reading p or closing its files. */
    if (stream) netins_udp_stream_close(stream);
    if (conn) netins_udp_close(conn);
    if (server) netins_udp_close(server);
    if (netins_udp_cleanup()) ok = 0;
    if (!ok) return -1;
    if (video_player_finish(p)) {
        fprintf(stderr, "video parse: %s\n", p->error);
        return -1;
    }
    if (result.accepted_bytes != p->offset || result.peer_received_bytes != p->offset) {
        fprintf(stderr, "video byte accounting failed\n");
        return -1;
    }
    return 0;
}

static FILE *
open_log(const char *dir, const char *name)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    return fopen(path, "wx");
}

static int
close_log(FILE *log)
{
    if (!log) return -1;
    int failed = ferror(log);
    return fclose(log) || failed;
}

int
main(int argc, char **argv)
{
    options_t o;
    video_player_t player;
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        usage();
        return 0;
    }
    if (parse(argc, argv, &o) || video_player_init(&player, o.config, (video_logs_t){0})) {
        usage();
        return 2;
    }
    if (mkdir(o.out, 0755)) {
        perror("create new video output directory");
        return 1;
    }
    video_logs_t logs = {open_log(o.out, "frame_receive.csv"),
                         open_log(o.out, "frame_play.csv"),
                         open_log(o.out, "buffer.csv"),
                         open_log(o.out, "stall_events.csv")};
    FILE *endpoint = open_log(o.out, "endpoint.csv");
    FILE *stats = open_log(o.out, "reorder.json");
    int failed = 0;
    if (!endpoint || !stats || !logs.receive || !logs.play || !logs.buffer || !logs.events) {
        perror("create video logs");
        failed = 1;
    } else {
        failed = video_player_init(&player, o.config, logs) || serve(&o, &player, endpoint, stats);
    }
    if (close_log(endpoint)) failed = 1;
    if (close_log(stats)) failed = 1;
    if (close_log(logs.receive)) failed = 1;
    if (close_log(logs.play)) failed = 1;
    if (close_log(logs.buffer)) failed = 1;
    if (close_log(logs.events)) failed = 1;
    if (!failed) {
        FILE *summary = open_log(o.out, "result.json");
        if (!summary || video_player_report(&player, summary)) failed = 1;
        if (close_log(summary)) failed = 1;
    }
    printf("[video_result] role=server success=%d received=%u played=%u stalls=%u\n",
           !failed, player.received, player.played, player.stalls);
    return failed;
}
